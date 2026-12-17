/*
 * GC heap: regions, handle tables, allocation, registries.
 * Design: CONCURRENT_GC.md.  The collector itself is in gc_collector.c.
 *
 * Heap
 *   One reserved address range split into 1 MB regions.  Objects are bump
 *   allocated; each starts with an 8-byte header placed at 8 mod 16 so the
 *   payload is 16-byte aligned.  Regions keep side bitmaps: object starts
 *   and two mark bitmaps (cycle parity).
 *
 * Handles
 *   Two handle tables of the same size.  gc_deref reads the front table.
 *   The JS thread writes every entry change to both ("dual write"), front
 *   first.  The collector builds moved addresses in the back table and the
 *   JS thread swaps the tables at a tick boundary.
 *
 * Threads
 *   Only the JS thread allocates engine objects.  The GC thread allocates
 *   copies in its own regions.  Regions are claimed with CAS; nothing here
 *   takes a lock.
 */
#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include <stdlib.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdatomic.h>
#include <pthread.h>
#include <time.h>

#include "quickjs.h"
#include "quickjs_gc_unified.h"
#include "quickjs-internal.h"
#include "gc_platform.h"
#include "gc_core.h"
#include "cyber_counters.h"

/* --- Event counters (cyber_counters.h) ----------------------------------- */

int g_cyber_counters_on;
uint64_t g_cyber_counters[CC_COUNT];
uint64_t g_cyber_alloc_count[CC_ALLOC_TYPES], g_cyber_alloc_bytes[CC_ALLOC_TYPES];

static void cyber_counters_dump(void);
/* (CYBER_COUNTERS_MARK=<prefix>: the counters printed at each console message starting with it, labeled with
 * it -- cyber_sampler_mark; the difference of two is what ran between them) */
void cyber_counters_dump_mark(const char *msg)
{
    if (!g_cyber_counters_on) return;
    fprintf(stderr, "[counters-mark] %.60s\n", msg);
    cyber_counters_dump();
}
static void cyber_counters_dump(void)
{
    static const char *const names[CC_COUNT] = {
#define CYBER_COUNTER_NAME(name) #name,
        CYBER_COUNTER_LIST(CYBER_COUNTER_NAME)
#undef CYBER_COUNTER_NAME
    };
    /* JSGCObjectTypeEnum's order. */
    static const char *const types[] = {
        "js_object", "function_bytecode", "shape", "var_ref", "async_function", "js_context",
        "js_runtime", "stack_frame", "function_def", "auto", "data", "js_string", "js_string_rope",
        "js_bigint", "module", "job_entry", "bytes",
    };
    for (int i = 0; i < CC_COUNT; i++)
        fprintf(stderr, "[counters] %s %llu\n", names[i], (unsigned long long)g_cyber_counters[i]);
    for (int i = 0; i < CC_ALLOC_TYPES; i++) {
        if (!g_cyber_alloc_count[i])
            continue;
        const char *t = i < (int)(sizeof(types) / sizeof(types[0])) ? types[i] : "other";
        fprintf(stderr, "[counters] alloc_%s %llu\n", t, (unsigned long long)g_cyber_alloc_count[i]);
        fprintf(stderr, "[counters] alloc_%s_bytes %llu\n", t, (unsigned long long)g_cyber_alloc_bytes[i]);
    }
    fflush(stderr);
}

/* (CYBER_COUNTERS=2: also once a second, between the log's other lines: tab processes are killed at the end
 * of a run, not exited) */
static void *cyber_counters_every(void *arg)
{
    (void)arg;
    for (;;) {
        struct timespec ts_ = { 1, 0 };
        nanosleep(&ts_, NULL);
        cyber_counters_dump();
    }
    return NULL;
}
__attribute__((constructor)) static void cyber_counters_init(void)
{
    const char *e = getenv("CYBER_COUNTERS");
    if (e && *e && strcmp(e, "0") != 0) {
        g_cyber_counters_on = 1;
        atexit(cyber_counters_dump);
        if (e[0] == '2') {
            pthread_t t;
            if (pthread_create(&t, NULL, cyber_counters_every, NULL) == 0) pthread_detach(t);
        }
    }
}

GCState g_gc;
GCPool g_pool;
extern struct GCCollector g_col_main;
extern struct GCConc g_conc_main;
GCDomain g_domains[GC_MAX_DOMAINS] = { [0] = { .id = 0, .col = &g_col_main, .conc = &g_conc_main, .used = true } };
__thread GCDomain *gc_tl_dom = &g_domains[0];
__thread GCDomRegs *gc_tl_regs = &g_domains[0].regs;
__thread _Atomic uint32_t *gc_tl_poll = &g_gc_poll_flag;
uint32_t g_gc_epoch;
__thread uint32_t gc_tl_epoch;
/* (g_core: the current domain's, gc_core.h) */

/* ============================================================================
 * Bit helpers
 * ============================================================================ */

static inline size_t gc_align16(size_t n) { return (n + 15) & ~(size_t)15; }

/* ============================================================================
 * Handles: addresses, and the liveness bitmap
 * ============================================================================
 * An object's handle is the index of its header's granule in the heap, so
 * it never changes and needs no table.  The liveness bitmap holds one bit
 * per granule, set at the header of every object from allocation to free;
 * its words for a region are committed when the region first comes into
 * use, and gc_handle_limit() bounds the committed part. */

#define ALIVE_REGION_WORDS (GC_REGION_HANDLES / 64)

GCHandleHistory *g_handle_history;
bool g_handle_no_reuse;

/* Commit what handles of region i need (its liveness words, and its
 * history entries when kept), then let them be used. */
static bool region_commit_handles(uint32_t i) {
    if (!gc_os_commit(&g_gc.alive[(size_t)i * ALIVE_REGION_WORDS], ALIVE_REGION_WORDS * sizeof(uint64_t)))
        return false;
    if (g_handle_history &&
        !gc_os_commit(&g_handle_history[(size_t)i * GC_REGION_HANDLES], GC_REGION_HANDLES * sizeof(GCHandleHistory)))
        return false;
    uint32_t limit = (i + 1) * GC_REGION_HANDLES;
    uint32_t cur = atomic_load(&g_gc.handle_limit);
    while (cur < limit && !atomic_compare_exchange_weak(&g_gc.handle_limit, &cur, limit)) {}
    return true;
}

void gc_core_set_alive(GCHandle h) {
    atomic_fetch_or_explicit((_Atomic uint64_t *)&g_gc.alive[h >> 6], (uint64_t)1 << (h & 63), memory_order_release);
}

bool gc_core_clear_handle(GCHandle h) {
    uint64_t bit = (uint64_t)1 << (h & 63);
    return atomic_fetch_and_explicit((_Atomic uint64_t *)&g_gc.alive[h >> 6], ~bit, memory_order_acq_rel) & bit;
}

static GCHandle gc_next_object_any(GCHandle prev);
/* (this domain's: a region of another's skipped whole) */
GCHandle gc_next_object(GCHandle prev) {
    GCHandle h = gc_next_object_any(prev);
    while (h != GC_HANDLE_NULL && !gc_core_handle_mine(h)) {
        uint32_t next_region = ((h >> (GC_REGION_SHIFT - 4)) + 1) << (GC_REGION_SHIFT - 4);
        h = gc_next_object_any(next_region - 1);
    }
    return h;
}
static GCHandle gc_next_object_any(GCHandle prev) {
    uint32_t limit = gc_handle_limit();
    uint32_t h = prev + 1;
    if (h >= limit) return GC_HANDLE_NULL;
    uint32_t w = h >> 6;
    uint64_t v = atomic_load((_Atomic uint64_t *)&g_gc.alive[w]) & (~(uint64_t)0 << (h & 63));
    for (;;) {
        if (v) {
            uint32_t r = (w << 6) + (uint32_t)__builtin_ctzll(v);
            return r < limit ? r : GC_HANDLE_NULL;
        }
        if (++w >= (limit + 63) / 64) return GC_HANDLE_NULL;
        v = atomic_load((_Atomic uint64_t *)&g_gc.alive[w]);
    }
}

static uint32_t cycles_done(void) {
    return (uint32_t)(g_core.stats.minor_cycles + g_core.stats.major_cycles);
}

void gc_core_note_freed(GCHandle h, int how) {
    if (g_handle_history && h < gc_handle_limit()) {
        g_handle_history[h].free_cycle = cycles_done();
        g_handle_history[h].freed_by = (uint8_t)how;
    }
}

/* The caller's frames, image-relative (for addr2line). */
/* ---- Allocation sites (QJS_GC_ALLOC_SITES, with the handle history) ----
 * Each allocation's call stack, interned: the history entry keeps its id. */
#define SITE_FRAMES 8
#define SITE_SLOTS  (1u << 16)
typedef struct AllocSite { uint64_t hash; void *frames[SITE_FRAMES]; uint8_t n; } AllocSite;
static AllocSite *g_sites;   /* slot 0 unused: id 0 = unknown */

static uint32_t alloc_site_here(void) {
#ifdef _WIN32
    extern unsigned short __stdcall RtlCaptureStackBackTrace(unsigned long, unsigned long, void **, unsigned long *);
    void *frames[SITE_FRAMES];
    unsigned long hash32 = 0;
    unsigned short n = RtlCaptureStackBackTrace(2, SITE_FRAMES, frames, &hash32);
    uint64_t hash = 1469598103934665603ull;
    for (unsigned short i = 0; i < n; i++) hash = (hash ^ (uintptr_t)frames[i]) * 1099511628211ull;
    if (!hash) hash = 1;
    for (uint32_t k = 0, i = (uint32_t)(hash % (SITE_SLOTS - 1)) + 1; k < SITE_SLOTS - 1;
         k++, i = i % (SITE_SLOTS - 1) + 1) {
        if (g_sites[i].hash == hash) return i;
        if (!g_sites[i].hash) {
            g_sites[i].hash = hash;
            memcpy(g_sites[i].frames, frames, n * sizeof(void *));
            g_sites[i].n = (uint8_t)n;
            return i;
        }
    }
#endif
    return 0;
}

int gc_debug_site_frames(uint32_t site, uint64_t *rvas, int max) {
    extern char __ImageBase;
    if (!g_sites || !site || site >= SITE_SLOTS) return 0;
    int n = g_sites[site].n < max ? g_sites[site].n : max;
    for (int i = 0; i < n; i++) rvas[i] = (uintptr_t)g_sites[site].frames[i] - (uintptr_t)&__ImageBase;
    return n;
}

static void stale_backtrace(void) {
#ifdef _WIN32
    extern unsigned short __stdcall RtlCaptureStackBackTrace(unsigned long, unsigned long, void **, unsigned long *);
    extern char __ImageBase;
    void *frames[24];
    unsigned short n = RtlCaptureStackBackTrace(2, 24, frames, NULL);
    fprintf(stderr, "[GC-STALE]   rvas:");
    for (unsigned short i = 0; i < n; i++)
        fprintf(stderr, " 0x%llx", (unsigned long long)((uintptr_t)frames[i] - (uintptr_t)&__ImageBase));
    fputc('\n', stderr);
#endif
}

/* Print what is known about handle h (QJS_GC_HISTORY). */
void gc_debug_report_stale_handle(GCHandle h, const char *where) {
    static const char *how[] = { "not freed", "gc_free from the JS thread",
                                 "stop-the-world sweep", "concurrent sweep" };
    fprintf(stderr, "[GC-STALE] %s: handle %u is %s", where, (unsigned)h, gc_handle_live(h) ? "live" : "dead");
    if (g_handle_history && h < gc_handle_limit()) {
        GCHandleHistory *e = &g_handle_history[h];
        fprintf(stderr, "; now type %u, allocated %s after %u cycles, %s after %u; object #%u at this address",
                e->type, e->alloc_young ? "young" : "old", e->alloc_cycle,
                how[e->freed_by & 3], e->free_cycle, e->uses);
        if (e->uses > 1)
            fprintf(stderr, "; before that type %u, allocated %s after %u cycles, freed by %s after %u",
                    e->prev_type, e->prev_young ? "young" : "old", e->prev_alloc_cycle,
                    how[e->prev_freed_by & 3], e->prev_free_cycle);
        fprintf(stderr, "; %u cycles done (%llu minor, %llu major)", cycles_done(),
                (unsigned long long)g_core.stats.minor_cycles, (unsigned long long)g_core.stats.major_cycles);
    }
    fputc('\n', stderr);
    stale_backtrace();
    if (g_core.trace_handle) gc_core_trace_dump(h);
    fflush(stderr);
}

#if GC_STALE_CHECK
/* Distinct (call site) uses of dead handles: counted, the first handle kept,
 * printed at exit by gc_debug_stale_dump. */
#define STALE_SITES 4096
static struct { void *site; GCHandle first; uint32_t n, type, freed_by; } g_stale[STALE_SITES];
static atomic_flag g_stale_lock = ATOMIC_FLAG_INIT;

void gc_debug_stale_deref(GCHandle handle, void *site) {
    if (!g_handle_history || handle >= gc_handle_limit()) return;
    GCHandleHistory *e = &g_handle_history[handle];
    if (!e->uses || e->freed_by == GC_FREED_NOT) return;   /* never an object, or in flux */
    bool fresh = false;
    while (atomic_flag_test_and_set_explicit(&g_stale_lock, memory_order_acquire)) {}
    size_t i = ((uintptr_t)site >> 2) % STALE_SITES;
    for (size_t k = 0; k < STALE_SITES; k++, i = (i + 1) % STALE_SITES) {
        if (g_stale[i].site == site) { g_stale[i].n++; break; }
        if (!g_stale[i].site) {
            g_stale[i].site = site; g_stale[i].first = handle; g_stale[i].n = 1;
            g_stale[i].type = e->type; g_stale[i].freed_by = e->freed_by;
            fresh = true;
            break;
        }
    }
    atomic_flag_clear_explicit(&g_stale_lock, memory_order_release);
    if (fresh) {
        /* Now as well as at exit: a later crash would lose the dump. */
        extern char __ImageBase;
        fprintf(stderr, "[GC-STALE] new site rva=0x%llx handle %u\n",
                (unsigned long long)((uintptr_t)site - (uintptr_t)&__ImageBase), (unsigned)handle);
        stale_backtrace();
        fflush(stderr);
    }
}

/* Print the call sites (image-relative, for addr2line) at exit. */
static void gc_debug_stale_dump(void) {
    extern char __ImageBase;
    size_t n = 0;
    for (size_t i = 0; i < STALE_SITES; i++)
        if (g_stale[i].site && ++n)
            fprintf(stderr, "[GC-STALE-SITE] rva=0x%llx count=%u first=%u type=%u freed_by=%u\n",
                    (unsigned long long)((uintptr_t)g_stale[i].site - (uintptr_t)&__ImageBase),
                    g_stale[i].n, (unsigned)g_stale[i].first, g_stale[i].type, g_stale[i].freed_by);
    fprintf(stderr, "[GC-STALE-SUMMARY] %zu sites\n", n);
    fflush(stderr);
}
#endif

/* ============================================================================
 * Regions
 * ============================================================================ */

#define BITMAP_WORDS ((GC_REGION_SIZE / GC_GRANULE) / 64)

static bool region_commit_metadata(GCRegion *r) {
    if (!r->line_first) {
        r->line_first = (uint8_t *)malloc(GC_LINES);
        r->mark_bits[0] = (uint64_t *)calloc(BITMAP_WORDS, sizeof(uint64_t));
        r->mark_bits[1] = (uint64_t *)calloc(BITMAP_WORDS, sizeof(uint64_t));
    }
    return r->line_first && r->mark_bits[0] && r->mark_bits[1];
}

/* Bring a claimed region's memory and bitmaps to a clean state. */
static bool region_prepare(GCRegion *r, bool fresh) {
    uint8_t *base = gc_core_region_start(r);
    if (!fresh && !r->decommitted && r->used_before)
        atomic_fetch_sub_explicit(&g_pool.free_committed, 1, memory_order_relaxed);
    if (fresh || r->decommitted) {
        if (!gc_os_commit(base, GC_REGION_SIZE)) return false;
        r->decommitted = false;
        if (fresh) {
            atomic_fetch_add(&g_pool.regions_committed, 1);
            if (!region_commit_handles((uint32_t)(r - g_pool.regions))) return false;
        }
    } else if (r->used_before && !r->zeroed) {
        memset(base, 0, GC_REGION_SIZE);
    }
    r->zeroed = false;
    atomic_store_explicit(&r->recycle_state, GC_RECYCLE_IDLE, memory_order_relaxed);
    if (r->free_lines) memset(r->free_lines, 0, GC_LINE_WORDS * sizeof(uint64_t));
    if (r->new_lines) memset(r->new_lines, 0, GC_LINE_WORDS * sizeof(uint64_t));
    atomic_store_explicit(&r->has_new_lines, false, memory_order_relaxed);
    if (!region_commit_metadata(r)) return false;
    memset(r->line_first, GC_LINE_CONT, GC_LINES);
    memset(r->mark_bits[0], 0, BITMAP_WORDS * sizeof(uint64_t));
    memset(r->mark_bits[1], 0, BITMAP_WORDS * sizeof(uint64_t));
    return true;
}

static void region_activate(GCRegion *r, uint32_t space, uint32_t head, uint32_t count) {
    uint8_t *base = gc_core_region_start(r);
    r->used_before = true;
    r->space = space;
    r->dom = gc_tl_dom->id;
    r->alloc_owner = GC_OWNER_NONE;
    r->live_bytes = 0;
    r->tams = (uintptr_t)base;
    r->safe_top = (uintptr_t)base + GC_HEADER_SIZE;
    r->scan_top = (uintptr_t)base + GC_HEADER_SIZE;
    r->collecting = false;
    r->has_young = false;
    r->pinned = false;
    r->permanent = false;
    r->humongous_head = head;
    r->humongous_count = count;
    atomic_store_explicit(&r->top, (uintptr_t)base + GC_HEADER_SIZE, memory_order_release);
    atomic_store_explicit(&r->state, space, memory_order_release);
    atomic_fetch_add(&g_pool.regions_in_use, 1);
}

/* Claim a region for allocation.  Lock-free: CAS a FREE region, or take a
 * never-used one by bumping the high-water mark. */
GCRegion *gc_core_region_acquire(uint32_t space) {
    uint32_t hwm = atomic_load_explicit(&g_pool.region_hwm, memory_order_acquire);
    uint32_t hint = atomic_load_explicit((_Atomic uint32_t *)&g_pool.region_hint, memory_order_relaxed);
    if (hint >= hwm) hint = 0;
    for (uint32_t n = 0; n < hwm; n++) {
        uint32_t i = hint + n;
        if (i >= hwm) i -= hwm;
        GCRegion *r = &g_pool.regions[i];
        if (atomic_load_explicit(&r->state, memory_order_relaxed) != GC_RS_FREE) continue;
        uint32_t expect = GC_RS_FREE;
        if (!atomic_compare_exchange_strong(&r->state, &expect, GC_RS_CLAIMED)) continue;
        atomic_store_explicit((_Atomic uint32_t *)&g_pool.region_hint, i + 1, memory_order_relaxed);
        if (!region_prepare(r, false)) {
            atomic_store(&r->state, GC_RS_FREE);
            return NULL;
        }
        region_activate(r, space, i, 1);
        return r;
    }
    uint32_t i = atomic_fetch_add(&g_pool.region_hwm, 1);
    if (i >= GC_MAX_REGIONS) {
        fprintf(stderr, "[GC] heap reservation exhausted\n");
        abort();
    }
    GCRegion *r = &g_pool.regions[i];
    atomic_store(&r->state, GC_RS_CLAIMED);
    if (!region_prepare(r, true)) {
        fprintf(stderr, "[GC] cannot commit region\n");
        abort();
    }
    region_activate(r, space, i, 1);
    return r;
}

/* Claim n contiguous regions for a humongous object. */
static GCRegion *region_acquire_humongous(uint32_t n) {
    uint32_t hwm = atomic_load_explicit(&g_pool.region_hwm, memory_order_acquire);
    for (uint32_t i = 0; i + n <= hwm; i++) {
        uint32_t k;
        for (k = 0; k < n; k++) {
            uint32_t expect = GC_RS_FREE;
            if (!atomic_compare_exchange_strong(&g_pool.regions[i + k].state, &expect, GC_RS_CLAIMED))
                break;
        }
        if (k < n) {
            while (k > 0) {
                k--;
                atomic_store(&g_pool.regions[i + k].state, GC_RS_FREE);
            }
            continue;
        }
        for (k = 0; k < n; k++) {
            if (!region_prepare(&g_pool.regions[i + k], false)) {
                fprintf(stderr, "[GC] cannot commit region\n");
                abort();
            }
        }
        for (k = 0; k < n; k++)
            region_activate(&g_pool.regions[i + k], k == 0 ? GC_RS_HUMONGOUS : GC_RS_HUMONGOUS_CONT,
                            i, k == 0 ? n : 0);
        return &g_pool.regions[i];
    }
    uint32_t i = atomic_fetch_add(&g_pool.region_hwm, n);
    if (i + n > GC_MAX_REGIONS) {
        fprintf(stderr, "[GC] heap reservation exhausted\n");
        abort();
    }
    for (uint32_t k = 0; k < n; k++) {
        GCRegion *r = &g_pool.regions[i + k];
        atomic_store(&r->state, GC_RS_CLAIMED);
        if (!region_prepare(r, true)) {
            fprintf(stderr, "[GC] cannot commit region\n");
            abort();
        }
    }
    for (uint32_t k = 0; k < n; k++)
        region_activate(&g_pool.regions[i + k], k == 0 ? GC_RS_HUMONGOUS : GC_RS_HUMONGOUS_CONT,
                        i, k == 0 ? n : 0);
    return &g_pool.regions[i];
}

/* Free regions kept committed, for a quick claim: the rest go back to the
 * OS (a page load frees hundreds of megabytes of them at a collection, and
 * zeroing them only to keep them was the larger cost). */
#define GC_FREE_COMMITTED_MAX 16

/* Return a region (or a whole humongous run) to the free pool. */
void gc_core_region_release(GCRegion *r) {
    uint32_t first = (uint32_t)(r - g_pool.regions);
    uint32_t count = atomic_load(&r->state) == GC_RS_HUMONGOUS ? r->humongous_count : 1;
    for (uint32_t k = 0; k < count; k++) {
        GCRegion *x = &g_pool.regions[first + k];
        x->collecting = false;
        x->pinned = false;
        x->permanent = false;
        x->live_bytes = 0;
        x->alloc_owner = GC_OWNER_NONE;
        if (g_core.poison || x->pages_off_n ||
            atomic_load_explicit(&g_pool.free_committed, memory_order_relaxed) >= GC_FREE_COMMITTED_MAX) {
            /* Pages inside its holes were given back, or enough free
             * regions are kept: give back all of it. */
            gc_os_decommit(gc_core_region_start(x), GC_REGION_SIZE);
            x->decommitted = true;
            atomic_fetch_sub_explicit(&g_pool.pages_decommitted, x->pages_off_n, memory_order_relaxed);
            memset(x->pages_off, 0, sizeof(x->pages_off));
            x->pages_off_n = 0;
        } else if (x->used_before) {
            /* Zero what was used now, on the thread that releases it (the
             * collector's, when concurrent), instead of the whole region
             * on the allocating thread when it is claimed again.  A
             * humongous continuation's top says nothing: all of it. */
            uint8_t *base = gc_core_region_start(x);
            uintptr_t top = atomic_load_explicit(&x->top, memory_order_acquire);
            size_t used = k == 0 && top > (uintptr_t)base && top <= (uintptr_t)base + GC_REGION_SIZE
                              ? (size_t)(top - (uintptr_t)base) : GC_REGION_SIZE;
            memset(base, 0, used);
            x->zeroed = true;
            atomic_fetch_add_explicit(&g_pool.free_committed, 1, memory_order_relaxed);
        }
        atomic_store_explicit(&x->state, GC_RS_FREE, memory_order_release);
        atomic_fetch_sub(&g_pool.regions_in_use, 1);
    }
}

/* ============================================================================
 * Allocation
 * ============================================================================ */

/* ---- Holes: reusing free lines of old regions without moving objects ----
 *
 * A line is free when no current object overlaps it.  After a major sweep,
 * each run of free lines below the region's top becomes a hole: it is
 * zeroed, and a dead object crossing either edge is cut at the edge (the
 * part past the hole's end gets a filler header), so walking the region
 * header by header still works: a zero header is free space, skipped with
 * the line bytes (gc_core_skip_free).  Allocating into a hole is a bump,
 * as in a fresh region. */

/* A dead (non-current) header of `total` bytes at p. */
static inline void write_filler(uintptr_t p, size_t total) {
    GCHeader *h = (GCHeader *)p;
    h->handle = GC_HANDLE_NULL;
    h->info = (uint32_t)JS_GC_OBJ_TYPE_DATA | (uint32_t)((total / GC_GRANULE) << GC_INFO_SIZE_SHIFT);
}

static inline uint32_t line_of(uintptr_t lb, uintptr_t p) { return (uint32_t)((p - lb) >> GC_LINE_SHIFT); }

/* ---- Hole pages given back to the OS ----
 *
 * The whole pages strictly inside a hole are decommitted when it is
 * formatted.  The page holding the hole's first header stays: walkers read
 * that (zero) header, and go past the hole with the line bytes alone.
 * Entering the hole commits its pages again, zeroed by the OS. */

static inline uint32_t page_of(const GCRegion *r, uintptr_t p) {
    return (uint32_t)((p - (uintptr_t)gc_core_region_start(r)) / GC_OS_PAGE_SIZE);
}

static inline bool page_off(const GCRegion *r, uint32_t pg) {
    return (r->pages_off[pg >> 6] >> (pg & 63)) & 1;
}

/* Zero [lo, hi) of a hole, skipping the pages given back (zero already). */
static void zero_hole(GCRegion *r, uintptr_t lo, uintptr_t hi) {
    while (lo < hi) {
        uintptr_t page_end = (lo & ~(uintptr_t)(GC_OS_PAGE_SIZE - 1)) + GC_OS_PAGE_SIZE;
        uintptr_t e = page_end < hi ? page_end : hi;
        if (!r->pages_off_n || !page_off(r, page_of(r, lo))) memset((void *)lo, 0, e - lo);
        lo = e;
    }
}

/* Give back the whole pages strictly inside hole [hs, he), in runs. */
static void decommit_hole_pages(GCRegion *r, uintptr_t hs, uintptr_t he) {
    uintptr_t base = (uintptr_t)gc_core_region_start(r);
    uint32_t p0 = page_of(r, hs) + 1, p1 = page_of(r, he);
    for (uint32_t pg = p0; pg < p1;) {
        if (page_off(r, pg)) { pg++; continue; }
        uint32_t q = pg;
        while (q < p1 && !page_off(r, q)) {
            r->pages_off[q >> 6] |= (uint64_t)1 << (q & 63);
            q++;
        }
        gc_os_decommit((void *)(base + (uintptr_t)pg * GC_OS_PAGE_SIZE), (size_t)(q - pg) * GC_OS_PAGE_SIZE);
        r->pages_off_n += q - pg;
        atomic_fetch_add_explicit(&g_pool.pages_decommitted, q - pg, memory_order_relaxed);
        pg = q;
    }
}

/* Commit again the pages of [lo, hi) that were given back. */
static void commit_hole_pages(GCRegion *r, uintptr_t lo, uintptr_t hi) {
    if (!r->pages_off_n) return;
    uintptr_t base = (uintptr_t)gc_core_region_start(r);
    uint32_t p0 = page_of(r, lo), p1 = page_of(r, hi - 1) + 1;
    for (uint32_t pg = p0; pg < p1;) {
        if (!page_off(r, pg)) { pg++; continue; }
        uint32_t q = pg;
        while (q < p1 && page_off(r, q)) {
            r->pages_off[q >> 6] &= ~((uint64_t)1 << (q & 63));
            q++;
        }
        if (!gc_os_commit((void *)(base + (uintptr_t)pg * GC_OS_PAGE_SIZE), (size_t)(q - pg) * GC_OS_PAGE_SIZE)) {
            fprintf(stderr, "[GC] out of memory (committing hole pages)\n");
            abort();
        }
        r->pages_off_n -= q - pg;
        atomic_fetch_sub_explicit(&g_pool.pages_decommitted, q - pg, memory_order_relaxed);
        pg = q;
    }
}

/* A page of the heap was given back (debug checks that read pages). */
bool gc_core_page_is_off(const void *p) {
    GCRegion *r = gc_core_region_of(p);
    return r && r->pages_off_n && page_off(r, page_of(r, (uintptr_t)p));
}

typedef struct { uintptr_t start, end; bool live; } HoleExtent;
static __thread HoleExtent *g_hole_ext;   /* sweeper-private scratch */
static __thread uint32_t g_hole_ext_cap;

size_t gc_core_format_holes(GCRegion *r) {
    uintptr_t lb = gc_core_line_base(r);
    uintptr_t top = atomic_load_explicit(&r->top, memory_order_acquire);
    if (top <= lb) return 0;
    uint32_t nlines = line_of(lb, top);   /* lines wholly below top */
    if (nlines > GC_LINES) nlines = GC_LINES;
    if (!nlines) return 0;
    if (!r->free_lines && !(r->free_lines = (uint64_t *)calloc(GC_LINE_WORDS, sizeof(uint64_t))))
        return 0;
    uint64_t live[GC_LINE_WORDS];
    memset(live, 0, sizeof(live));
    /* Object extents in address order, and the lines live objects touch. */
    uint32_t n = 0;
    for (uintptr_t p = lb; p < top;) {
        GCHeader *h = (GCHeader *)p;
        size_t total = gc_header_total_size(h);
        if (!total) { p = gc_core_skip_free(r, p, top); continue; }
        if (n == g_hole_ext_cap) {
            uint32_t cap = g_hole_ext_cap ? g_hole_ext_cap * 2 : 4096;
            HoleExtent *ne = (HoleExtent *)realloc(g_hole_ext, cap * sizeof(HoleExtent));
            if (!ne) return 0;
            g_hole_ext = ne;
            g_hole_ext_cap = cap;
        }
        bool cur = gc_core_header_is_current(h);
        g_hole_ext[n++] = (HoleExtent){ p, p + total, cur };
        if (cur) {
            uint32_t l0 = line_of(lb, p), l1 = line_of(lb, p + total - 1);
            for (uint32_t l = l0; l <= l1 && l < GC_LINES; l++) live[l >> 6] |= (uint64_t)1 << (l & 63);
        }
        p += total;
    }
    memset(r->free_lines, 0, GC_LINE_WORDS * sizeof(uint64_t));
    size_t free_bytes = 0;
    uint32_t k = 0;
    for (uint32_t i = 0; i < nlines;) {
        if ((live[i >> 6] >> (i & 63)) & 1) { i++; continue; }
        uint32_t j = i;
        while (j < nlines && !((live[j >> 6] >> (j & 63)) & 1)) j++;
        uintptr_t hs = lb + ((uintptr_t)i << GC_LINE_SHIFT), he = lb + ((uintptr_t)j << GC_LINE_SHIFT);
        /* A (dead) object crossing the start: cut it there. */
        while (k < n && g_hole_ext[k].end <= hs) k++;
        if (k < n && g_hole_ext[k].start < hs) {
            GCHeader *h = (GCHeader *)g_hole_ext[k].start;
            h->info = (h->info & GC_INFO_TYPE_MASK) |
                      (uint32_t)(((hs - g_hole_ext[k].start) / GC_GRANULE) << GC_INFO_SIZE_SHIFT);
        }
        /* A (dead) object crossing the end: its tail becomes a filler. */
        uint32_t k2 = k;
        while (k2 < n && g_hole_ext[k2].end <= he) k2++;
        if (k2 < n && g_hole_ext[k2].start < he && g_hole_ext[k2].end > he) {
            write_filler(he, g_hole_ext[k2].end - he);
            r->line_first[j] = 0;
        }
        /* Allocations come zeroed: so does the hole, here on the sweeping
         * thread rather than the allocating one. */
        zero_hole(r, hs, he);
        /* (QJS_GC_HOLE_DECOMMIT=0: a hole's whole pages kept committed) */
        static int hole_dec_ = -1;
        if (hole_dec_ < 0) { const char *e_ = getenv("QJS_GC_HOLE_DECOMMIT"); hole_dec_ = !(e_ && e_[0] == '0'); }
        if (hole_dec_) decommit_hole_pages(r, hs, he);
        /* Marks stick between cycles (marked = old): objects allocated here
         * must start unmarked. */
        for (uint32_t g = gc_core_granule_of(r, (void *)hs), ge = gc_core_granule_of(r, (void *)he); g < ge; g++) {
            r->mark_bits[0][g >> 6] &= ~((uint64_t)1 << (g & 63));
            r->mark_bits[1][g >> 6] &= ~((uint64_t)1 << (g & 63));
        }
        r->line_first[i] = 0;
        memset(r->line_first + i + 1, GC_LINE_CONT, j - i - 1);
        for (uint32_t l = i; l < j; l++) r->free_lines[l >> 6] |= (uint64_t)1 << (l & 63);
        free_bytes += he - hs;
        k = k2;
        i = j;
    }
    return free_bytes;
}

/* Offer region r (its holes formatted) to the recycling contexts. */
void gc_core_offer_recyclable(GCRegion *r) {
    while (atomic_flag_test_and_set_explicit(&g_core.recyclable_lock, memory_order_acquire)) {}
    if (g_core.recyclable_n == g_core.recyclable_cap) {
        uint32_t cap = g_core.recyclable_cap ? g_core.recyclable_cap * 2 : 256;
        uint32_t *nr = (uint32_t *)realloc(g_core.recyclable, cap * sizeof(uint32_t));
        if (nr) { g_core.recyclable = nr; g_core.recyclable_cap = cap; }
    }
    if ((!r->in_recyclable || r->rec_dom != g_dom_id) && g_core.recyclable_n < g_core.recyclable_cap) {
        g_core.recyclable[g_core.recyclable_n++] = (uint32_t)(r - g_pool.regions);
        r->rec_dom = g_dom_id;
        r->in_recyclable = true;
    }
    atomic_flag_clear_explicit(&g_core.recyclable_lock, memory_order_release);
}

/* Take an AVAILABLE region with holes, or NULL. */
static GCRegion *take_recyclable(void) {
    GCRegion *got = NULL;
    while (atomic_flag_test_and_set_explicit(&g_core.recyclable_lock, memory_order_acquire)) {}
    while (g_core.recyclable_n && !got) {
        GCRegion *r = &g_pool.regions[g_core.recyclable[--g_core.recyclable_n]];
        if (r->rec_dom == g_dom_id) r->in_recyclable = false;
        uint32_t expect = GC_RECYCLE_AVAILABLE;
        if (atomic_load_explicit(&r->state, memory_order_acquire) == GC_RS_OLD && r->dom == g_dom_id &&
            atomic_compare_exchange_strong(&r->recycle_state, &expect, GC_RECYCLE_OWNED))
            got = r;
    }
    atomic_flag_clear_explicit(&g_core.recyclable_lock, memory_order_release);
    return got;
}

void gc_core_flag_new_lines(GCRegion *r, uint32_t from, uint32_t to) {
    if (!r->new_lines && !(r->new_lines = (uint64_t *)calloc(GC_LINE_WORDS, sizeof(uint64_t)))) {
        fprintf(stderr, "[GC] out of memory (line flags)\n");
        abort();
    }
    for (uint32_t l = from; l < to; l++)
        atomic_fetch_or_explicit((_Atomic uint64_t *)&r->new_lines[l >> 6], (uint64_t)1 << (l & 63),
                                 memory_order_release);
    atomic_store_explicit(&r->has_new_lines, true, memory_order_release);
}

/* The rest of a context's hole, at mark start.  Objects allocated before it
 * must stay in the cycle (the line holding the cursor has some), so the
 * context moves on to the next line boundary first: what it allocates from
 * there on is in flagged lines only. */
static void flag_ctx_hole(GCAllocCtx *a) {
    if (!a->in_hole) return;
    uintptr_t lb = gc_core_line_base(a->region);
    uintptr_t next = lb + (((uintptr_t)a->top - lb + GC_LINE_SIZE - 1) & ~(GC_LINE_SIZE - 1));
    if (next > (uintptr_t)a->end) next = (uintptr_t)a->end;
    a->top = a->line_end = (uint8_t *)next;
    gc_core_flag_new_lines(a->region, line_of(lb, next), line_of(lb, (uintptr_t)a->end));
}

void gc_core_flag_context_holes(void) {
    GCAllocCtx *all[] = { &g_core.js_young, &g_core.js_young_overflow, &g_core.js_old, &g_core.js_old_overflow,
                          &g_core.js_perm, &g_core.gc_copy, &g_core.gc_copy_overflow };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) flag_ctx_hole(all[i]);
}

void gc_core_clear_new_lines(void) {
    uint32_t hwm = atomic_load(&g_pool.region_hwm);
    for (uint32_t i = 0; i < hwm; i++) {
        GCRegion *r = &g_pool.regions[i];
        if (!gc_core_region_mine_live(r)) continue;   /* (another domain's, or not in use) */
        if (!atomic_load_explicit(&r->has_new_lines, memory_order_relaxed)) continue;
        atomic_store_explicit(&r->has_new_lines, false, memory_order_release);
        memset(r->new_lines, 0, GC_LINE_WORDS * sizeof(uint64_t));
    }
}

/* The first hole of r at or after line `from` with at least `min` bytes:
 * lines [*pi, *pj).  False when there is none. */
static bool find_hole(const GCRegion *r, uint32_t from, size_t min, uint32_t *pi, uint32_t *pj) {
    for (;;) {
        uint32_t w = from >> 6;
        if (w >= GC_LINE_WORDS) return false;
        /* First free line at or after `from`, then the first live one after it. */
        uint64_t v = r->free_lines[w] & (~(uint64_t)0 << (from & 63));
        while (!v) {
            if (++w >= GC_LINE_WORDS) return false;
            v = r->free_lines[w];
        }
        uint32_t i = (w << 6) + (uint32_t)__builtin_ctzll(v);
        if (i >= GC_LINES) return false;
        v = ~r->free_lines[w] & (~(uint64_t)0 << (i & 63));
        while (!v && ++w < GC_LINE_WORDS) v = ~r->free_lines[w];
        uint32_t j = v ? (w << 6) + (uint32_t)__builtin_ctzll(v) : GC_LINES;
        if (j > GC_LINES) j = GC_LINES;
        if (((size_t)(j - i) << GC_LINE_SHIFT) >= min) {
            *pi = i;
            *pj = j;
            return true;
        }
        from = j;
    }
}

/* Move a recycling context into hole [i, j) of its region, claiming it: its
 * lines are no longer free for anyone else. */
static void enter_hole(GCAllocCtx *a, uint32_t i, uint32_t j) {
    GCRegion *r = a->region;
    commit_hole_pages(r, gc_core_line_base(r) + ((uintptr_t)i << GC_LINE_SHIFT),
                      gc_core_line_base(r) + ((uintptr_t)j << GC_LINE_SHIFT));
    for (uint32_t l = i; l < j; l++) r->free_lines[l >> 6] &= ~((uint64_t)1 << (l & 63));
    a->top = (uint8_t *)(gc_core_line_base(r) + ((uintptr_t)i << GC_LINE_SHIFT));
    a->end = (uint8_t *)(gc_core_line_base(r) + ((uintptr_t)j << GC_LINE_SHIFT));
    a->line_end = a->top;
    a->next_line = j;
    a->in_hole = true;
    if (atomic_load_explicit(&g_core.cycle_active, memory_order_acquire)) gc_core_flag_new_lines(r, i, j);
}

/* Leave the current hole, giving its unused whole lines back. */
static void leave_hole(GCAllocCtx *a) {
    GCRegion *r = a->region;
    uintptr_t lb = gc_core_line_base(r);
    uint32_t from = (uint32_t)(((uintptr_t)a->top - lb + GC_LINE_SIZE - 1) >> GC_LINE_SHIFT);
    uint32_t to = line_of(lb, (uintptr_t)a->end);
    for (uint32_t l = from; l < to; l++) r->free_lines[l >> 6] |= (uint64_t)1 << (l & 63);
    a->in_hole = false;
}

/* Into the region's first hole, at or after the current one, that fits
 * `total` bytes; false when none does. */
static bool next_hole_fitting(GCAllocCtx *a, size_t total) {
    uint32_t i, j;
    if (!find_hole(a->region, a->next_line, total, &i, &j)) return false;
    if (a->in_hole) leave_hole(a);
    enter_hole(a, i, j);
    return true;
}

static bool region_has_free_lines(const GCRegion *r) {
    for (uint32_t w = 0; w < GC_LINE_WORDS; w++) if (r->free_lines[w]) return true;
    return false;
}

/* Hand a recycling context's region back: offered again while it has free
 * lines (holes the context skipped or left unused), idle otherwise. */
static void give_back_region(GCRegion *r) {
    r->alloc_owner = GC_OWNER_NONE;
    if (region_has_free_lines(r)) {
        atomic_store_explicit(&r->recycle_state, GC_RECYCLE_AVAILABLE, memory_order_release);
        gc_core_offer_recyclable(r);
    } else {
        atomic_store_explicit(&r->recycle_state, GC_RECYCLE_IDLE, memory_order_release);
    }
}

/* Give up the context's region (not its overflow one). */
static void ctx_retire_region(GCAllocCtx *a) {
    if (a->region) {
        if (a->in_hole) {
            /* Holes lie below top; the region's top does not move.  The rest
             * of the hole stays zero (free space) and goes back. */
            leave_hole(a);
            give_back_region(a->region);
        } else {
            atomic_store_explicit(&a->region->top, (uintptr_t)a->top, memory_order_release);
            a->region->alloc_owner = GC_OWNER_NONE;
        }
    }
    a->region = NULL;
    a->top = a->end = a->line_end = NULL;
    a->in_hole = false;
}

void gc_core_alloc_ctx_retire(GCAllocCtx *a) {
    if (a->overflow) ctx_retire_region(a->overflow);
    ctx_retire_region(a);
}

/* Objects up to this size may go into holes. */
#define GC_HOLE_MAX_OBJECT ((size_t)8 << 10)

/* Take [top, top + total), which reaches past the current line: record
 * where headers start in the lines it enters (the lines it covers whole
 * are continued already: fresh regions and holes start out that way). */
static inline GCHeader *alloc_cross(GCAllocCtx *a, size_t total, uint32_t info) {
    GCRegion *r = a->region;
    uintptr_t lb = gc_core_line_base(r), p = (uintptr_t)a->top, end = p + total;
    uint32_t lp = line_of(lb, p), le = line_of(lb, end);
    if (((p - lb) & (GC_LINE_SIZE - 1)) == 0) r->line_first[lp] = 0;
    /* The next header goes at end, the first in its line unless that is
     * p's own; at a hole's end one is there already. */
    if (le != lp && end < (uintptr_t)a->end)
        r->line_first[le] = (uint8_t)(((end - lb) & (GC_LINE_SIZE - 1)) >> 4);
    uintptr_t next = lb + ((uintptr_t)(le + 1) << GC_LINE_SHIFT);
    a->line_end = (uint8_t *)(next < (uintptr_t)a->end ? next : (uintptr_t)a->end);
    a->top = (uint8_t *)end;
    GCHeader *hdr = (GCHeader *)p;
    hdr->info = info;
    if (!a->in_hole) atomic_store_explicit(&r->top, end, memory_order_release);
    return hdr;
}

/* Bump-allocate in the context's fresh region, taking a new one when the
 * object does not fit. */
static GCHeader *bump_alloc(GCAllocCtx *a, size_t total, uint32_t info) {
    if (!a->top || a->top + total > a->end || a->in_hole) {
        ctx_retire_region(a);
        GCRegion *r = gc_core_region_acquire(a->space);
        if (!r) return NULL;
        r->alloc_owner = a->owner;
        r->has_young = !a->permanent;
        r->permanent = a->permanent;
        a->region = r;
        a->top = (uint8_t *)atomic_load_explicit(&r->top, memory_order_relaxed);
        a->end = gc_core_region_start(r) + GC_LINES_END_OFFSET;
        a->line_end = a->top;
    }
    return alloc_cross(a, total, info);
}

static GCHeader *hole_alloc(GCAllocCtx *a, size_t total, uint32_t info);

/* Allocate in a recycling context's overflow context: holes that fit, then
 * a fresh region. */
static GCHeader *overflow_alloc(GCAllocCtx *o, size_t total, uint32_t info) {
    if (o->top && o->top + total < o->line_end) {
        GCHeader *hdr = (GCHeader *)o->top;
        o->top += total;
        hdr->info = info;
        if (!o->in_hole) atomic_store_explicit(&o->region->top, (uintptr_t)o->top, memory_order_release);
        return hdr;
    }
    GCHeader *hdr = o->recycles && g_core.holes ? hole_alloc(o, total, info) : NULL;
    return hdr ? hdr : bump_alloc(o, total, info);
}

/* A recycling context's allocation from holes: the current hole (or, for an
 * object bigger than a line that does not fit there, the overflow context),
 * the region's later holes that fit, then other recyclable regions.  NULL
 * when none fits (the caller bump-allocates as usual). */
static GCHeader *hole_alloc(GCAllocCtx *a, size_t total, uint32_t info) {
    /* Skipping the rest of a hole for an object bigger than a line would
     * waste it: small objects fill it later. */
    bool overflows = total > GC_LINE_SIZE && a->overflow;
    if (a->in_hole) {
        if (a->top + total <= a->end) return alloc_cross(a, total, info);
        if (overflows) return overflow_alloc(a->overflow, total, info);
        if (next_hole_fitting(a, total)) return alloc_cross(a, total, info);
        ctx_retire_region(a);
    }
    /* Only when the context needs new space: keep filling a fresh region it
     * already has. */
    if (a->region && a->top + total <= a->end) return NULL;
    /* Regions none of whose holes fit go back after the search, so that it
     * does not take them again. */
    GCRegion *skipped[8];
    uint32_t ns = 0;
    GCHeader *hdr = NULL;
    GCRegion *r;
    while (ns < 8 && (r = take_recyclable())) {
        if (a->region) ctx_retire_region(a);
        r->alloc_owner = a->owner;
        r->has_young = true;
        a->region = r;
        a->next_line = 0;
        a->in_hole = false;
        if (next_hole_fitting(a, total)) {
            hdr = alloc_cross(a, total, info);
            break;
        }
        /* Keep the region for the small objects its holes fit. */
        if (overflows && next_hole_fitting(a, 0)) {
            hdr = overflow_alloc(a->overflow, total, info);
            break;
        }
        a->region = NULL;
        skipped[ns++] = r;
    }
    for (uint32_t k = 0; k < ns; k++) give_back_region(skipped[k]);
    return hdr;
}

GCHeader *gc_core_alloc_object_memory(GCAllocCtx *a, size_t payload, JSGCObjectTypeEnum type) {
    size_t total = gc_align16(payload + GC_HEADER_SIZE);
    if (total < GC_GRANULE) total = GC_GRANULE;
    uint32_t info = (uint32_t)type | (uint32_t)((total / GC_GRANULE) << GC_INFO_SIZE_SHIFT);

    /* Fast path: the object ends inside the current line.  The memory is
     * zero (fresh regions and holes both are), so the header is all. */
    uint8_t *p = a->top;
    if (likely(p + total < a->line_end)) {
        a->top = p + total;
        GCHeader *hdr = (GCHeader *)p;
        hdr->info = info;
        /* Publish the new top so the collector can see the object. */
        if (!a->in_hole) atomic_store_explicit(&a->region->top, (uintptr_t)a->top, memory_order_release);
        return hdr;
    }

    if (total > ((size_t)(UINT32_MAX >> GC_INFO_SIZE_SHIFT)) * GC_GRANULE) {
        fprintf(stderr, "[GC] object too large (%zu bytes)\n", payload);
        abort();
    }
    if (total >= GC_HUMONGOUS_MIN) {
        uint32_t n = (uint32_t)((total + GC_HEADER_SIZE + GC_REGION_SIZE - 1) >> GC_REGION_SHIFT);
        GCRegion *r = region_acquire_humongous(n);
        /* (an atom's string this big is permanent too: no cycle may free it, as the atom table names it by
         * index.  Its regions were left collectable, so Gemini's 1.3 MB atoms were freed under the table and a
         * later look-up of a string with the same hash read the given-back memory) */
        if (a->permanent)
            for (uint32_t k = 0; k < n; k++) r[k].permanent = true;
        GCHeader *hdr = (GCHeader *)(gc_core_region_start(r) + GC_HEADER_SIZE);
        hdr->info = info;
        atomic_store_explicit(&r->top, (uintptr_t)hdr + total, memory_order_release);
        return hdr;
    }

    if (a->recycles && g_core.holes && total <= GC_HOLE_MAX_OBJECT) {
        GCHeader *hdr = hole_alloc(a, total, info);
        if (hdr) return hdr;
    }

    return bump_alloc(a, total, info);
}

/* Types that live long from birth go straight to old space. */
static bool type_starts_old(JSGCObjectTypeEnum type) {
    switch (type) {
    case JS_GC_OBJ_TYPE_JS_RUNTIME:
    case JS_GC_OBJ_TYPE_JS_CONTEXT:
    case JS_GC_OBJ_TYPE_SHAPE:
    case JS_GC_OBJ_TYPE_FUNCTION_BYTECODE:
    case JS_GC_OBJ_TYPE_MODULE:
    case JS_GC_OBJ_TYPE_FUNCTION_DEF:
        return true;
    default:
        return false;
    }
}

/* Debug (QJS_GC_ALLOC_PROFILE=path): the calling stack once every
 * QJS_GC_ALLOC_PROFILE_KB (default 16) kilobytes allocated, a line per
 * sample "bytes type rva..." (the bytes since the last sample, so the lines
 * add up to what was allocated; return addresses relative to the image),
 * for a profile of what allocates. */
static int g_aprof = -1;
static FILE *g_aprof_file;
static uint64_t g_aprof_stride, g_aprof_since;

static void aprof_close(void) {
    if (g_aprof_file) fclose(g_aprof_file);
    g_aprof_file = NULL;
}

static void __attribute__((noinline)) aprof_note(JSGCObjectTypeEnum type, size_t size) {
    if (g_aprof < 0) {
        const char *path = getenv("QJS_GC_ALLOC_PROFILE");
        char pp_[600];
        extern unsigned long __stdcall GetCurrentProcessId(void);
        if (path && path[0]) snprintf(pp_, sizeof pp_, "%s.%lu", path, (unsigned long)GetCurrentProcessId());
        g_aprof_file = path && path[0] ? fopen(pp_, "w") : NULL;   /* (one file per process: <path>.<pid>) */
        g_aprof = g_aprof_file != NULL;
        const char *kb = getenv("QJS_GC_ALLOC_PROFILE_KB");
        g_aprof_stride = (uint64_t)((kb && atoi(kb) > 0) ? atoi(kb) : 16) * 1024;
        if (g_aprof) atexit(aprof_close);
        if (!g_aprof) return;
    }
    g_aprof_since += size;
    if (g_aprof_since < g_aprof_stride) return;
    void *frames[48];
    int n = 0;
#ifdef _WIN32
    extern char __ImageBase;
    extern unsigned short __stdcall RtlCaptureStackBackTrace(unsigned long, unsigned long, void **, unsigned long *);
    n = RtlCaptureStackBackTrace(2, 48, frames, NULL);
    uintptr_t base = (uintptr_t)&__ImageBase;
#else
    uintptr_t base = 0;
#endif
    fprintf(g_aprof_file, "%llu %u", (unsigned long long)g_aprof_since, (unsigned)type);
    for (int i = 0; i < n; i++) fprintf(g_aprof_file, " %llx", (unsigned long long)((uintptr_t)frames[i] - base));
    fputc('\n', g_aprof_file);
    g_aprof_since = 0;
}

bool g_gc_forbid_checking;
static _Thread_local int gc_tl_forbid;

void gc_forbid_enter(void) {
    static int init = -1;
    if (init < 0) {
        init = getenv("CYBER_GC_FORBID_CHECK") != NULL;
        if (init)
            g_gc_forbid_checking = true;
    }
    if (g_gc_forbid_checking)
        gc_tl_forbid++;
}

void gc_forbid_leave(void) {
    if (g_gc_forbid_checking)
        gc_tl_forbid--;
}

void gc_forbid_check_slow(const char *what) {
    if (gc_tl_forbid) {
        fprintf(stderr, "[gc-forbid] %s during a stencil compile\n", what);
        fflush(stderr);
        abort();
    }
}

/* Diagnostics (QJS_GC_DATA_SITES=1): the call stack that made each live data block, in a direct-mapped table by
 * address (a later block at a colliding address replaces one), reported by gc_data_sites_report(). */
typedef struct { uintptr_t h; uint32_t site, type; } DataSite;
#define DSITE_N (1u << 24)
static DataSite *g_dsites;
static int g_dsites_on = -1;
static void dsite_note(GCHandle h, JSGCObjectTypeEnum type) {
    if (g_dsites_on < 0) {
        g_dsites_on = getenv("QJS_GC_DATA_SITES") != NULL;
        if (g_dsites_on) {
            g_dsites = (DataSite *)calloc(DSITE_N, sizeof(DataSite));
            if (!g_sites) g_sites = (AllocSite *)calloc(SITE_SLOTS, sizeof(AllocSite));
            if (!g_dsites || !g_sites) g_dsites_on = 0;
        }
    }
    if (!g_dsites_on) return;
    DataSite *e = &g_dsites[((uintptr_t)h >> 4) & (DSITE_N - 1)];
    e->site = alloc_site_here();
    e->type = type;
    e->h = (uintptr_t)h;
}
typedef struct { uint64_t bytes[SITE_SLOTS]; uint64_t n[SITE_SLOTS]; uint64_t unknown; uint32_t type; } DsAgg;
static void dsite_cb(GCHandle h, void *d) {
    DsAgg *a = (DsAgg *)d;
    uint64_t sz = gc_header_total_size(gc_header_from_handle(h));
    DataSite *e = &g_dsites[((uintptr_t)h >> 4) & (DSITE_N - 1)];
    if (e->h != (uintptr_t)h || e->type != a->type || !e->site) { a->unknown += sz; return; }
    a->bytes[e->site] += sz;
    a->n[e->site]++;
}
void gc_data_sites_report(int type, int top) {
    if (g_dsites_on != 1) return;
    static DsAgg a;
    memset(&a, 0, sizeof(a));
    a.type = (uint32_t)type;
    gc_for_each_object_of_type((JSGCObjectTypeEnum)type, dsite_cb, &a);
    extern char __ImageBase;
    fprintf(stderr, "[gc sites] type %d: unknown %.1f MB\n", type, a.unknown / 1048576.0);
    for (int k = 0; k < top; k++) {
        uint32_t best = 0;
        for (uint32_t i = 1; i < SITE_SLOTS; i++) if (a.bytes[i] > a.bytes[best]) best = i;
        if (!a.bytes[best]) break;
        fprintf(stderr, "[gc sites] %8.2f MB %8llu blocks:", a.bytes[best] / 1048576.0, (unsigned long long)a.n[best]);
        for (int j = 0; j < g_sites[best].n; j++) {
            uintptr_t pc = (uintptr_t)g_sites[best].frames[j], base = (uintptr_t)&__ImageBase;
            if (pc >= base && pc < base + 0x10000000) fprintf(stderr, " 0x%llx", (unsigned long long)(pc - base + 0x140000000ull));
            else fprintf(stderr, " ext");
        }
        fprintf(stderr, "\n");
        a.bytes[best] = 0;
    }
}

static int g_alloc_fast = -1;

static GCHandle gc_alloc_in(size_t size, JSGCObjectTypeEnum type, bool old, bool permanent) {
    /* Fast path: an object (not permanent) that fits the current free span, with no debug feature on -- the
     * bump of gc_core_alloc_object_memory, the handle, the alive bit, and the pacing count told every 4 KB rather than
     * per object (a minor cycle starts at most 4 KB late).  QJS_GC_ALLOC_FAST=0: off */
    if (likely(!permanent && g_alloc_fast > 0 && !g_gc_forbid_checking && !g_handle_history &&
               g_dsites_on == 0 && g_aprof == 0 && !g_cyber_counters_on)) {
        GCDomain *d = gc_tl_dom;
        if (likely(!d->core.trace_handle && type != JS_GC_OBJ_TYPE_JS_CONTEXT)) {
            bool young = !old && d->core.nursery_enabled;
            GCAllocCtx *a = young ? &d->core.js_young : &d->core.js_old;
            size_t total = gc_align16(size + GC_HEADER_SIZE);
            if (total < GC_GRANULE) total = GC_GRANULE;
            uint8_t *p = a->top;
            if (likely(p != NULL && p + total <= a->end && total < GC_HUMONGOUS_MIN)) {
                uint32_t info = (uint32_t)type | (uint32_t)((total / GC_GRANULE) << GC_INFO_SIZE_SHIFT);
                GCHeader *hdr;
                if (likely(p + total < a->line_end)) {
                    a->top = p + total;
                    hdr = (GCHeader *)p;
                    hdr->info = info;
                    if (!a->in_hole) atomic_store_explicit(&a->region->top, (uintptr_t)a->top, memory_order_release);
                } else {
                    /* (into the next line(s) of the same free span: what hole_alloc and bump_alloc do then) */
                    hdr = alloc_cross(a, total, info);
                }
                GCHandle h = gc_handle_of_header(hdr);
                hdr->handle = h;
                gc_core_set_alive(h);
                a->note_pending += (uint32_t)total;
                if (unlikely(a->note_pending >= 4096)) {
                    uint32_t n = a->note_pending;
                    a->note_pending = 0;
                    gc_core_note_allocation(n, young);
                }
                return h;
            }
        }
    }
    if (unlikely(g_alloc_fast < 0)) {
        const char *e = getenv("QJS_GC_ALLOC_FAST");
        g_alloc_fast = !(e && e[0] == '0');
    }
    gc_forbid_check("gc allocation");
    if (!g_gc.initialized && !gc_init()) return GC_HANDLE_NULL;
    bool young = !old && !permanent && g_core.nursery_enabled;
    GCAllocCtx *a = permanent ? &g_core.js_perm : young ? &g_core.js_young : &g_core.js_old;
    CC_ALLOC(type, size);
    GCHeader *hdr = gc_core_alloc_object_memory(a, size, type);
    if (!hdr) {
        fprintf(stderr, "[GC] out of memory allocating %zu bytes\n", size);
        abort();
    }
    /* The handle is the address. */
    GCHandle h = gc_handle_of_header(hdr);
    hdr->handle = h;
    if (g_handle_history) {
        GCHandleHistory *e = &g_handle_history[h];
        if (e->uses) {
            e->prev_alloc_cycle = e->alloc_cycle;
            e->prev_free_cycle = e->free_cycle;
            e->prev_type = e->type;
            e->prev_freed_by = e->freed_by;
            e->prev_young = e->alloc_young;
        }
        e->uses++;
        e->alloc_cycle = cycles_done();
        e->free_cycle = 0;
        e->type = (uint16_t)type;
        e->freed_by = GC_FREED_NOT;
        e->alloc_young = young;
        e->site = g_sites ? alloc_site_here() : 0;
    }
    gc_core_set_alive(h);
    if (__builtin_expect(g_dsites_on != 0, 0)) dsite_note(h, type);
    GC_TRACE(h, type == JS_GC_OBJ_TYPE_STACK_FRAME ? "allocated (frame)" : "allocated");
    if (type == JS_GC_OBJ_TYPE_JS_CONTEXT)
        gc_core_registry_add(&g_core.contexts, h);
    gc_core_note_allocation(gc_header_total_size(hdr), young);
    if (__builtin_expect(g_aprof != 0, 0)) aprof_note(type, size);
    return h;
}

/* Debug (QJS_GC_ALLOC_STATS=1): allocations by calling site and by type,
 * printed at exit, to see what a page allocates. */
#define ALLOC_SITES 4096
static int g_alloc_stats = -1;
static struct { void *site; uint64_t n, bytes; uint32_t type; } g_asites[ALLOC_SITES];
static uint64_t g_atype_n[32], g_atype_bytes[32];

static void alloc_stats_dump(void) {
    extern char __ImageBase;
    uint64_t tn = 0, tb = 0;
    for (int t = 0; t < 32; t++) { tn += g_atype_n[t]; tb += g_atype_bytes[t]; }
    fprintf(stderr, "[ALLOC-STATS] %llu allocations, %llu bytes\n", (unsigned long long)tn, (unsigned long long)tb);
    for (int t = 0; t < 32; t++)
        if (g_atype_n[t])
            fprintf(stderr, "[ALLOC-STATS] type %d: %llu allocations, %llu bytes\n", t,
                    (unsigned long long)g_atype_n[t], (unsigned long long)g_atype_bytes[t]);
    uint32_t order[ALLOC_SITES], n = 0;
    for (uint32_t i = 0; i < ALLOC_SITES; i++) if (g_asites[i].site) order[n++] = i;
    for (uint32_t a = 0; a < n && a < 40; a++)
        for (uint32_t b = a + 1; b < n; b++)
            if (g_asites[order[b]].n > g_asites[order[a]].n) { uint32_t t = order[a]; order[a] = order[b]; order[b] = t; }
    for (uint32_t a = 0; a < n && a < 40; a++) {
        uint32_t i = order[a];
        fprintf(stderr, "[ALLOC-SITE] rva=0x%llx type %u: %llu allocations, %llu bytes\n",
                (unsigned long long)((uintptr_t)g_asites[i].site - (uintptr_t)&__ImageBase), g_asites[i].type,
                (unsigned long long)g_asites[i].n, (unsigned long long)g_asites[i].bytes);
    }
    fflush(stderr);
}

static inline void alloc_stats_note(void *site, JSGCObjectTypeEnum type, size_t size) {
    if (g_alloc_stats < 0) {
        g_alloc_stats = getenv("QJS_GC_ALLOC_STATS") != NULL;
        if (g_alloc_stats) atexit(alloc_stats_dump);
    }
    if (!g_alloc_stats) return;
    g_atype_n[type & 31]++;
    g_atype_bytes[type & 31] += size;
    size_t i = ((uintptr_t)site >> 2) % ALLOC_SITES;
    for (size_t k = 0; k < ALLOC_SITES; k++, i = (i + 1) % ALLOC_SITES) {
        if (g_asites[i].site == site) { g_asites[i].n++; g_asites[i].bytes += size; return; }
        if (!g_asites[i].site) {
            g_asites[i].site = site; g_asites[i].n = 1; g_asites[i].bytes = size; g_asites[i].type = type;
            return;
        }
    }
}

GCHandle gc_alloc(size_t size, JSGCObjectTypeEnum gc_obj_type) {
    if (unlikely(g_alloc_stats)) alloc_stats_note(__builtin_return_address(0), gc_obj_type, size);
    return gc_alloc_in(size, gc_obj_type, type_starts_old(gc_obj_type), false);
}

GCHandle gc_alloc_old(size_t size, JSGCObjectTypeEnum gc_obj_type) {
    if (unlikely(g_alloc_stats)) alloc_stats_note(__builtin_return_address(0), gc_obj_type, size);
    return gc_alloc_in(size, gc_obj_type, true, false);
}

GCHandle gc_alloc_ex(size_t size, JSGCObjectTypeEnum gc_obj_type, GCHandleArrayType array_type) {
    /* Atoms are permanent: they go to regions no cycle looks at, so the
     * collector never has to mark them. */
    bool atom = array_type == GC_HANDLE_ARRAY_ATOM;
    GCHandle h = gc_alloc_in(size, gc_obj_type, atom || type_starts_old(gc_obj_type), atom);
    if (h == GC_HANDLE_NULL) return h;
    if (array_type == GC_HANDLE_ARRAY_ATOM)
        gc_handle_array_add(&g_gcr.atom_handles, h);
    else if (array_type == GC_HANDLE_ARRAY_WEAKREF)
        gc_handle_array_add(&g_gcr.weakref_handles, h);
    return h;
}

GCHandle gc_realloc(GCHandle handle, size_t new_size) {
    if (handle == GC_HANDLE_NULL)
        return gc_alloc(new_size, JS_GC_OBJ_TYPE_DATA);
    if (new_size == 0) return GC_HANDLE_NULL;
    void *old_ptr = gc_deref(handle);
    if (!old_ptr) return gc_alloc(new_size, JS_GC_OBJ_TYPE_DATA);
    GCHeader *old_hdr = gc_header(old_ptr);
    JSGCObjectTypeEnum type = gc_header_type(old_hdr);
    size_t old_size = gc_header_payload_size(old_hdr);
    GCRegion *orr = gc_core_region_of(old_hdr);
    /* Objects never move: the new size is a new object, with a new handle,
     * which the caller stores where the old one was.  The old one is left to
     * the collector rather than freed: a holder the caller does not know of
     * (a shape shared by other objects) keeps a valid object. */
    bool perm = orr && orr->permanent;
    GCHandle nh = gc_alloc_in(new_size, type, perm || type_starts_old(type), perm);
    void *np = gc_deref(nh);
    size_t n = old_size < new_size ? old_size : new_size;
    memcpy(np, old_ptr, n);
    gc_dirty_range(np, n);
    return nh;
}

GCHandle gc_realloc2(GCHandle handle, size_t new_size, size_t *pslack) {
    GCHandle h = gc_realloc(handle, new_size);
    if (pslack && h != GC_HANDLE_NULL) {
        size_t usable = gc_usable_size(h);
        *pslack = usable > new_size ? usable - new_size : 0;
    }
    return h;
}

void gc_free(GCHandle handle) {
    if (!gc_handle_live(handle)) return;
    /* Atomic: a concurrent sweep may be freeing the same (unreachable)
     * object.  Its memory is reused once a sweep formats it into a hole. */
    if (gc_core_clear_handle(handle)) {
        GC_TRACE(handle, "gc_free");
        if (g_handle_history) gc_core_note_freed(handle, GC_FREED_JS);
    }
}

/* ============================================================================
 * Queries
 * ============================================================================ */

JSGCObjectTypeEnum gc_handle_get_type(GCHandle handle) {
    return gc_handle_get_type_inline(handle);
}

bool (gc_handle_is_valid)(GCHandle handle) {
    return gc_handle_live(handle);
}

bool gc_ptr_in_heap(void *ptr) {
    uintptr_t off = (uintptr_t)ptr - (uintptr_t)g_gc.heap_base;
    return g_gc.heap_base && off < g_gc.heap_reserved;
}

bool gc_ptr_is_valid(void *ptr) {
    return gc_ptr_to_handle(ptr) != GC_HANDLE_NULL;
}

/* The object whose memory (header or payload) contains p, current or not. */
GCHeader *gc_core_object_containing(const void *p) {
    GCRegion *r = gc_core_region_of(p);
    if (!r) return NULL;
    uint32_t st = atomic_load_explicit(&r->state, memory_order_acquire);
    if (st == GC_RS_HUMONGOUS_CONT) {
        r = &g_pool.regions[r->humongous_head];
        st = atomic_load_explicit(&r->state, memory_order_acquire);
    }
    if (!gc_core_region_in_use(st)) return NULL;
    uintptr_t a = (uintptr_t)p, lb = gc_core_line_base(r);
    uintptr_t top = atomic_load_explicit(&r->top, memory_order_acquire);
    if (a >= top || a < lb) return NULL;
    if (st == GC_RS_HUMONGOUS) {
        GCHeader *hdr = (GCHeader *)lb;
        size_t total = gc_header_total_size(hdr);
        return total && a < lb + total ? hdr : NULL;
    }
    /* Back to the last line where a header starts at or before p, then
     * forward header by header (a line's worth, for small objects). */
    uint32_t l = (uint32_t)((a - lb) >> GC_LINE_SHIFT);
    if (l >= GC_LINES) return NULL;
    uintptr_t h;
    for (;;) {
        uint8_t b = atomic_load_explicit((_Atomic uint8_t *)&r->line_first[l], memory_order_acquire);
        if (b != GC_LINE_CONT && (h = lb + ((uintptr_t)l << GC_LINE_SHIFT) + ((uintptr_t)b << 4)) <= a) break;
        if (l == 0) return NULL;
        l--;
    }
    for (;;) {
        size_t total = gc_header_total_size((GCHeader *)h);
        if (!total) return NULL;   /* p lies in free space */
        if (a < h + total) return (GCHeader *)h;
        h += total;
    }
}

uintptr_t gc_core_next_header(const GCRegion *r, uintptr_t p, uintptr_t limit) {
    uintptr_t lb = gc_core_line_base(r);
    uint32_t l = (uint32_t)((p - lb) >> GC_LINE_SHIFT);
    if (l < GC_LINES && r->line_first[l] != GC_LINE_CONT) {
        uintptr_t q = lb + ((uintptr_t)l << GC_LINE_SHIFT) + ((uintptr_t)r->line_first[l] << 4);
        if (q >= p) return q < limit ? q : limit;
    }
    return gc_core_skip_free(r, p, limit);
}

GCHandle gc_ptr_to_handle(void *ptr) {
    GCHeader *hdr = gc_core_object_containing(ptr);
    if (!hdr || !gc_core_header_is_current(hdr)) return GC_HANDLE_NULL;
    return hdr->handle;
}

void gc_dirty_range_slow(const void *p, size_t size) {
#if GC_SOFTWARE_DIRTY
    if (!size) return;
    uintptr_t off = (uintptr_t)p - (uintptr_t)g_gc.heap_base;
    if (off >= g_gc.heap_reserved) return;
    uintptr_t last = off + size - 1;
    for (uintptr_t c = off >> GC_CARD_SHIFT; c <= (last >> GC_CARD_SHIFT); c++)
        atomic_store_explicit((_Atomic uint8_t *)&g_gc.cards[c], 1, memory_order_release);
#else
    (void)p; (void)size;
#endif
}

/* ============================================================================
 * Registries: contexts, finalizers, roots (JS thread)
 * ============================================================================ */

/* ============================================================================
 * Retired storage
 * ============================================================================ */

static __thread void **g_retired;
static __thread uint32_t g_retired_n, g_retired_cap;

void gc_core_retire(void *p) {
    if (!p) return;
    if (g_retired_n == g_retired_cap) {
        uint32_t cap = g_retired_cap ? g_retired_cap * 2 : 64;
        void **n = (void **)realloc(g_retired, cap * sizeof(void *));
        if (!n) return;   /* leak rather than free under a reader */
        g_retired = n;
        g_retired_cap = cap;
    }
    g_retired[g_retired_n++] = p;
}

void gc_core_free_retired(void) {
    for (uint32_t i = 0; i < g_retired_n; i++) free(g_retired[i]);
    g_retired_n = 0;
}

/* A thread that ran the GC ending (a worker's, or its collector): its scratch goes with it. */
void gc_core_thread_scratch_free(void) {
    gc_core_free_retired();
    free(g_retired);
    g_retired = NULL;
    g_retired_cap = 0;
    free(g_hole_ext);
    g_hole_ext = NULL;
    g_hole_ext_cap = 0;
}

/* Grow storage the GC thread may read: copy, publish, retire the old. */
static void *grow_shared(void *old, size_t old_bytes, size_t new_bytes) {
    void *n = calloc(1, new_bytes);
    if (!n) return NULL;
    if (old) memcpy(n, old, old_bytes);
    gc_core_retire(old);
    return n;
}

void gc_core_registry_add(GCRegistry *reg, GCHandle h) {
    if (reg->count == reg->cap) {
        uint32_t cap = reg->cap ? reg->cap * 2 : 16;
        GCRegistryEntry *n = (GCRegistryEntry *)grow_shared(reg->items, reg->cap * sizeof(*n),
                                                            cap * sizeof(*n));
        if (!n) return;
        atomic_store_explicit((_Atomic(GCRegistryEntry *) *)&reg->items, n, memory_order_release);
        reg->cap = cap;
    }
    reg->items[reg->count].handle = h;
    reg->items[reg->count].fn = NULL;
    atomic_store_explicit((_Atomic uint32_t *)&reg->count, reg->count + 1, memory_order_release);
}

void gc_set_handle_finalizer(GCHandle handle, GCFinalizerFunc *finalizer) {
    if (handle == GC_HANDLE_NULL) return;
    for (uint32_t i = 0; i < g_core.finalizers.count; i++) {
        if (g_core.finalizers.items[i].handle == handle) {
            g_core.finalizers.items[i].fn = finalizer;
            return;
        }
    }
    gc_core_registry_add(&g_core.finalizers, handle);
    if (g_core.finalizers.count)
        g_core.finalizers.items[g_core.finalizers.count - 1].fn = finalizer;
}

/* gc_set_handle_finalizer() for a handle known to have none (a new object):
 * no search of the registry. */
void gc_add_handle_finalizer(GCHandle handle, GCFinalizerFunc *finalizer) {
    if (handle == GC_HANDLE_NULL) return;
    gc_core_registry_add(&g_core.finalizers, handle);
    if (g_core.finalizers.count)
        g_core.finalizers.items[g_core.finalizers.count - 1].fn = finalizer;
}

GCFinalizerFunc *gc_get_handle_finalizer(GCHandle handle) {
    for (uint32_t i = 0; i < g_core.finalizers.count; i++)
        if (g_core.finalizers.items[i].handle == handle)
            return g_core.finalizers.items[i].fn;
    return NULL;
}

/* One-character strings (charAt, str[i], one-character slices), made once per heap domain and kept
 * as roots: each was a new allocation, ~45 ms of YouTube's watch page load.  Strings are shared
 * without copies already (atoms, constants), so handing out the same one is safe.  The table is
 * the current domain's; a domain made anew (a new epoch) starts empty.  QJS_CHAR_CACHE=0: off. */
GCHandle *gc_char1_cache(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("QJS_CHAR_CACHE"); on = !(e && e[0] == '0'); }
    if (!on || !gc_tl_dom) return NULL;
    static GCHandle cache[GC_MAX_DOMAINS][256];
    static uint32_t epoch[GC_MAX_DOMAINS];
    uint32_t id = gc_tl_dom->id;
    if (id >= GC_MAX_DOMAINS) return NULL;
    if (epoch[id] != gc_tl_epoch) {
        memset(cache[id], 0, sizeof cache[id]);
        epoch[id] = gc_tl_epoch;
    }
    return cache[id];
}

/* The decimal strings of 0..GC_INT_STR_N-1 (String(i), i + "px", array keys), the same way
 * (String(int) allocated each time, ~25 ns).  QJS_CHAR_CACHE=0: off too. */
GCHandle *gc_int_str_cache(void) {
    static GCHandle cache[GC_MAX_DOMAINS][GC_INT_STR_N];
    static uint32_t epoch[GC_MAX_DOMAINS];
    if (!gc_char1_cache()) return NULL;
    uint32_t id = gc_tl_dom->id;
    if (epoch[id] != gc_tl_epoch) {
        memset(cache[id], 0, sizeof cache[id]);
        epoch[id] = gc_tl_epoch;
    }
    return cache[id];
}

bool gc_add_root(GCHandle handle) {
    gc_forbid_check("gc_add_root");
    if (handle == GC_HANDLE_NULL) return true;
    gc_core_registry_add(&g_core.roots, handle);
    return true;
}

void gc_remove_root(GCHandle handle) {
    gc_forbid_check("gc_remove_root");
    /* From the end: roots are mostly removed in the reverse order they were
     * added (the parser's scoped pairs), so the match is near the top. */
    for (uint32_t i = g_core.roots.count; i-- > 0;) {
        if (g_core.roots.items[i].handle == handle) {
            g_core.roots.items[i] = g_core.roots.items[--g_core.roots.count];
            return;
        }
    }
}

void gc_core_walk_region(GCRegion *r, uintptr_t from, uintptr_t to,
                         void (*fn)(GCHeader *hdr, void *opaque), void *opaque) {
    uint8_t *p = (uint8_t *)from;
    while ((uintptr_t)p < to) {
        GCHeader *hdr = (GCHeader *)p;
        size_t total = gc_header_total_size(hdr);
        if (!total) { p = (uint8_t *)gc_core_skip_free(r, (uintptr_t)p, to); continue; }
        fn(hdr, opaque);
        p += total;
    }
}

typedef struct TypeWalk {
    JSGCObjectTypeEnum type;
    GCTypeIteratorFunc func;
    void *user_data;
} TypeWalk;

static void type_walk_cb(GCHeader *hdr, void *opaque) {
    TypeWalk *w = (TypeWalk *)opaque;
    if (gc_header_type(hdr) == w->type && gc_core_header_is_current(hdr))
        w->func(hdr->handle, w->user_data);
}

void gc_for_each_object_of_type(JSGCObjectTypeEnum type, GCTypeIteratorFunc func, void *user_data) {
    if (!func || !g_gc.initialized) return;
    if (type == JS_GC_OBJ_TYPE_JS_CONTEXT) {
        for (uint32_t i = 0; i < g_core.contexts.count; i++) {
            GCHandle h = g_core.contexts.items[i].handle;
            if (gc_handle_live(h) && gc_handle_get_type_inline(h) == JS_GC_OBJ_TYPE_JS_CONTEXT)
                func(h, user_data);
        }
        return;
    }
    TypeWalk w = { type, func, user_data };
    uint32_t hwm = atomic_load_explicit(&g_pool.region_hwm, memory_order_acquire);
    for (uint32_t i = 0; i < hwm; i++) {
        GCRegion *r = &g_pool.regions[i];
        if (!gc_core_region_mine_live(r)) continue;   /* (another domain's, or not in use) */
        uint32_t st = atomic_load_explicit(&r->state, memory_order_acquire);
        if (!gc_core_region_in_use(st)) continue;
        gc_core_walk_region(r, (uintptr_t)gc_core_region_start(r) + GC_HEADER_SIZE,
                            atomic_load_explicit(&r->top, memory_order_acquire), type_walk_cb, &w);
    }
}

static void count_cb(GCHandle h, void *d) { (void)h; (*(uint32_t *)d)++; }

uint32_t gc_count_objects_of_type(JSGCObjectTypeEnum type) {
    uint32_t n = 0;
    gc_for_each_object_of_type(type, count_cb, &n);
    return n;
}

/* ============================================================================
 * Handle arrays (engine registries)
 * ============================================================================ */

int gc_handle_array_init(JSHandleArray *arr, uint32_t capacity) {
    if (!arr) return -1;
    if (capacity == 0) capacity = 16;
    arr->handles = (GCHandle *)calloc(capacity, sizeof(GCHandle));
    if (!arr->handles) return -1;
    arr->count = 0;
    arr->capacity = capacity;
    return 0;
}

void gc_handle_array_free(JSHandleArray *arr) {
    if (!arr) return;
    free(arr->handles);
    arr->handles = NULL;
    arr->count = 0;
    arr->capacity = 0;
}

int gc_handle_array_add(JSHandleArray *arr, GCHandle handle) {
    return gc_handle_array_push_with_index(arr, handle, NULL);
}

int gc_handle_array_push_with_index(JSHandleArray *arr, GCHandle handle, uint32_t *out_index) {
    if (!arr || handle == GC_HANDLE_NULL) return -1;
    if (arr->count >= arr->capacity) {
        /* The GC thread may be reading the array (weak processing). */
        uint32_t cap = arr->capacity ? arr->capacity * 2 : 16;
        GCHandle *n = (GCHandle *)grow_shared(arr->handles, arr->capacity * sizeof(GCHandle),
                                              cap * sizeof(GCHandle));
        if (!n) return -1;
        atomic_store_explicit((_Atomic(GCHandle *) *)&arr->handles, n, memory_order_release);
        arr->capacity = cap;
    }
    uint32_t index = arr->count;
    arr->handles[index] = handle;
    atomic_store_explicit((_Atomic uint32_t *)&arr->count, index + 1, memory_order_release);
    if (out_index) *out_index = index;
    return 0;
}

void gc_handle_array_remove(JSHandleArray *arr, GCHandle handle) {
    if (!arr || handle == GC_HANDLE_NULL) return;
    for (uint32_t i = 0; i < arr->count; i++) {
        if (arr->handles[i] == handle) {
            arr->handles[i] = GC_HANDLE_FREED;
            return;
        }
    }
}

void gc_handle_array_compact(JSHandleArray *arr) {
    if (!arr) return;
    uint32_t j = 0;
    for (uint32_t i = 0; i < arr->count; i++) {
        GCHandle h = arr->handles[i];
        if (!gc_handle_array_entry_is_valid(h) || !gc_handle_live(h)) continue;
        arr->handles[j++] = h;
    }
    arr->count = j;
}

/* ============================================================================
 * Initialization
 * ============================================================================ */

/* A heap kept by gc_cleanup for the next gc_init (gc_keep_heap_once: a
 * new document in this process): its reservation, region table, liveness
 * words and cards, with every region it used zeroed and free, still
 * committed up to GC_KEEP_REGIONS of them.  The next heap claims them
 * without the OS's page faults (thousands a document). */
#define GC_KEEP_REGIONS 64
static struct {
    bool on;
    void *reservation;
    uint8_t *base;
    GCRegion *regions;
    uint32_t hwm, committed;
    uint64_t *alive;
    uint8_t *cards;
} g_kept;
static bool g_keep_next;

void gc_keep_heap_once(void) { g_keep_next = true; }

/* (gc_cleanup's part, while g_core still describes the heap) */
static bool gc_keep_heap(void) {
    if (!g_keep_next || g_handle_history || g_core.poison || g_core.trace_handle) return false;
    g_keep_next = false;
    uint32_t hwm = atomic_load(&g_pool.region_hwm), kept = 0;
    for (uint32_t i = 1; i < hwm; i++) {
        GCRegion *x = &g_pool.regions[i];
        if (x->decommitted) continue;
        uint8_t *base = gc_core_region_start(x);
        if (kept >= GC_KEEP_REGIONS) {
            gc_os_decommit(base, GC_REGION_SIZE);
            x->decommitted = true;
            atomic_fetch_sub_explicit(&g_pool.pages_decommitted, x->pages_off_n, memory_order_relaxed);
            memset(x->pages_off, 0, sizeof(x->pages_off));
            x->pages_off_n = 0;
            continue;
        }
        if (x->pages_off_n) {
            /* (the pages its holes gave back: committed again, zero; the rest zeroed here) */
            if (!gc_os_commit(base, GC_REGION_SIZE)) {
                gc_os_decommit(base, GC_REGION_SIZE);
                x->decommitted = true;
                memset(x->pages_off, 0, sizeof(x->pages_off));
                x->pages_off_n = 0;
                continue;
            }
            for (uint32_t pg = 0; pg < GC_REGION_SIZE / GC_OS_PAGE_SIZE; pg++)
                if (!page_off(x, pg)) memset(base + (size_t)pg * GC_OS_PAGE_SIZE, 0, GC_OS_PAGE_SIZE);
            memset(x->pages_off, 0, sizeof(x->pages_off));
            x->pages_off_n = 0;
        } else if (atomic_load(&x->state) != GC_RS_FREE || !x->zeroed) {
            memset(base, 0, GC_REGION_SIZE);
        }
        x->zeroed = true;
        x->used_before = true;
        kept++;
    }
    g_kept.on = true;
    g_kept.reservation = g_pool.heap_reservation;
    g_kept.base = g_gc.heap_base;
    g_kept.regions = g_pool.regions;
    g_kept.hwm = hwm;
    g_kept.committed = kept;
    g_kept.alive = g_gc.alive;
    g_kept.cards = g_gc.cards;
    return true;
}

/* (gc_init's part: the kept heap as the new one's, every region free) */
static bool gc_take_kept_heap(void) {
    g_kept.on = false;
    g_pool.heap_reservation = g_kept.reservation;
    g_gc.heap_base = g_kept.base;
    g_gc.heap_reserved = GC_HEAP_RESERVE;
    g_pool.regions = g_kept.regions;
    g_gc.alive = g_kept.alive;
    g_gc.cards = g_kept.cards;
    uint32_t hwm = g_kept.hwm;
    for (uint32_t i = 1; i < hwm; i++) {
        GCRegion *x = &g_pool.regions[i];
        x->space = 0;
        x->alloc_owner = GC_OWNER_NONE;
        x->humongous_head = x->humongous_count = 0;
        x->collecting = x->permanent = x->pinned = x->has_young = false;
        atomic_store(&x->top, 0);
        x->tams = x->safe_top = x->scan_top = 0;
        x->live_bytes = 0;
        atomic_store(&x->recycle_state, GC_RECYCLE_IDLE);
        atomic_store(&x->has_new_lines, false);
        x->in_recyclable = false;
        atomic_store(&x->state, GC_RS_FREE);
    }
    memset(g_gc.alive, 0, (size_t)hwm * ALIVE_REGION_WORDS * sizeof(uint64_t));
#if GC_SOFTWARE_DIRTY
    memset(g_gc.cards, 0, ((size_t)hwm * GC_REGION_SIZE) >> GC_CARD_SHIFT);
#endif
    atomic_store(&g_pool.regions[0].state, GC_RS_CLAIMED);
    atomic_store(&g_pool.region_hwm, hwm);
    atomic_store(&g_pool.regions_committed, hwm - 1);
    atomic_store(&g_pool.free_committed, g_kept.committed);
    atomic_store(&g_gc.handle_limit, 0);
    for (uint32_t i = 0; i < hwm; i++)
        if (!region_commit_handles(i)) return false;
    return true;
}

bool gc_init(void) {
    if (g_gc.initialized) return true;
    memset(&g_core, 0, sizeof(g_core));

    const char *lv = getenv("QJS_GC_LOG");
    g_core.log_level = lv ? atoi(lv) : 0;
    g_core.poison = getenv("QJS_GC_POISON") != NULL;
    {
        const char *hz = getenv("QJS_GC_HOLES");
        g_core.holes = !hz || atoi(hz) != 0;
    }
    g_core.trace_handle = getenv("QJS_GC_TRACE") != NULL;
    g_handle_no_reuse = getenv("QJS_GC_NO_REUSE") != NULL;
    if (g_handle_no_reuse || getenv("QJS_GC_HISTORY")) {
        /* Indexed by handle: committed region by region with the
         * liveness bitmap. */
        g_handle_history = (GCHandleHistory *)gc_os_reserve((size_t)GC_MAX_HANDLES * sizeof(GCHandleHistory), false);
        if (getenv("QJS_GC_ALLOC_SITES") && !g_sites) g_sites = (AllocSite *)calloc(SITE_SLOTS, sizeof(AllocSite));
        /* A handle is an address: keeping freed ones dead means never
         * reusing memory, so no holes and no released regions. */
        if (g_handle_no_reuse) {
            g_core.holes = false;
            fprintf(stderr, "[GC] QJS_GC_NO_REUSE: freed handles stay dead (memory is not reused)%s\n",
                    GC_STALE_CHECK ? ", dead dereferences are reported at exit" : "");
        }
#if GC_STALE_CHECK
        if (g_handle_no_reuse) atexit(gc_debug_stale_dump);
#endif
    }

    if (g_kept.on) {
        if (!gc_take_kept_heap()) return false;
        goto contexts;
    }
    /* Reserve one extra region so the base can be region-aligned. */
    size_t reserve = GC_HEAP_RESERVE + GC_REGION_SIZE;
    /* The OS write watch: the dirty tracking itself, or what the barrier
     * checker compares the cards with. */
    bool watch = gc_os_has_write_watch() && (!GC_SOFTWARE_DIRTY || getenv("QJS_GC_BARRIER_CHECK"));
    g_pool.heap_reservation = gc_os_reserve(reserve, watch);
    if (!g_pool.heap_reservation) {
        fprintf(stderr, "[GC] cannot reserve %zu bytes of address space\n", reserve);
        return false;
    }
    uintptr_t b = (uintptr_t)g_pool.heap_reservation;
    g_gc.heap_base = (uint8_t *)((b + GC_REGION_SIZE - 1) & ~((uintptr_t)GC_REGION_SIZE - 1));
    g_gc.heap_reserved = GC_HEAP_RESERVE;

    g_pool.regions = (GCRegion *)calloc(GC_MAX_REGIONS, sizeof(GCRegion));
#if GC_SOFTWARE_DIRTY
    size_t card_bytes = GC_HEAP_RESERVE >> GC_CARD_SHIFT;
    g_gc.cards = (uint8_t *)gc_os_reserve(card_bytes, false);
    if (g_gc.cards && !gc_os_commit(g_gc.cards, card_bytes)) g_gc.cards = NULL;
#endif
    g_gc.alive = (uint64_t *)gc_os_reserve((size_t)GC_MAX_HANDLES / 8, false);
    if (!g_pool.regions || !g_gc.alive
#if GC_SOFTWARE_DIRTY
        || !g_gc.cards
#endif
        ) {
        fprintf(stderr, "[GC] initialization failed\n");
        return false;
    }
    /* Region 0 is never used: handle 0, its first header, is
     * GC_HANDLE_NULL.  Its handles still have (zero) liveness bits. */
    atomic_store(&g_pool.regions[0].state, GC_RS_CLAIMED);
    atomic_store(&g_pool.region_hwm, 1);
    atomic_store(&g_gc.handle_limit, 0);
    if (!region_commit_handles(0)) return false;

contexts:
    gc_core_domain_init(NULL);
    gc_core_config_defaults();
    g_domains[0].epoch = gc_tl_epoch = __atomic_add_fetch(&g_gc_epoch, 1, __ATOMIC_SEQ_CST);
    g_gc.initialized = true;
    return true;
}

void gc_core_domain_init(const GCCore *from) {
    if (from) {
        g_core.log_level = from->log_level;
        g_core.poison = from->poison;
        g_core.holes = from->holes;
        g_core.trace_handle = from->trace_handle;
        g_core.config = from->config;
    }
    /* Young objects are the unmarked ones, wherever they are: the young
     * context fills holes like the others. */
    g_core.js_young.space = GC_RS_OLD;
    g_core.js_young.owner = GC_OWNER_JS;
    g_core.js_young.recycles = true;
    g_core.js_young_overflow.space = GC_RS_OLD;
    g_core.js_young_overflow.owner = GC_OWNER_JS;
    g_core.js_young_overflow.recycles = true;
    g_core.js_young.overflow = &g_core.js_young_overflow;
    g_core.js_old.space = GC_RS_OLD;
    g_core.js_old.recycles = true;
    g_core.js_old.owner = GC_OWNER_JS;
    g_core.js_perm.space = GC_RS_OLD;
    g_core.js_perm.owner = GC_OWNER_JS;
    g_core.js_perm.permanent = true;
    g_core.gc_copy.space = GC_RS_OLD;
    g_core.gc_copy.recycles = true;
    g_core.gc_copy.owner = GC_OWNER_GC;
    g_core.js_old_overflow.space = GC_RS_OLD;
    g_core.js_old_overflow.owner = GC_OWNER_JS;
    g_core.js_old_overflow.recycles = true;
    g_core.js_old.overflow = &g_core.js_old_overflow;
    g_core.gc_copy_overflow.space = GC_RS_OLD;
    g_core.gc_copy_overflow.owner = GC_OWNER_GC;
    g_core.gc_copy.overflow = &g_core.gc_copy_overflow;

    gc_handle_array_init(&g_gcr.atom_handles, 1024);
    gc_handle_array_init(&g_gcr.weakmap_handles, 64);
    gc_handle_array_init(&g_gcr.weakref_handles, 64);
    gc_handle_array_init(&g_gcr.finrec_handles, 64);
    gc_handle_array_init(&g_gcr.viewed_buffers, 64);

    g_core.js_thread_id = gc_os_thread_id();
}

void gc_core_domain_release_regions(void) {
    uint32_t hwm = atomic_load(&g_pool.region_hwm);
    for (uint32_t i = 1; i < hwm; i++) {
        GCRegion *r = &g_pool.regions[i];
        if (!gc_core_region_mine_live(r)) continue;
        if (atomic_load(&r->state) == GC_RS_HUMONGOUS_CONT) continue;   /* (with its head) */
        uint32_t count = atomic_load(&r->state) == GC_RS_HUMONGOUS ? r->humongous_count : 1;
        memset(g_gc.alive + (size_t)i * ALIVE_REGION_WORDS, 0, (size_t)count * ALIVE_REGION_WORDS * sizeof(uint64_t));
        atomic_store(&r->recycle_state, GC_RECYCLE_IDLE);
        /* (its dom stays until another domain claims it: 0 would make it the main domain's meanwhile) */
        gc_core_region_release(r);
    }
}

void gc_core_domain_free_tables(void) {
    gc_handle_array_free(&g_gcr.atom_handles);
    gc_handle_array_free(&g_gcr.weakmap_handles);
    gc_handle_array_free(&g_gcr.weakref_handles);
    gc_handle_array_free(&g_gcr.finrec_handles);
    gc_handle_array_free(&g_gcr.viewed_buffers);
    free(g_core.contexts.items);
    free(g_core.finalizers.items);
    free(g_core.roots.items);
    free(g_core.recyclable);
    gc_core_free_retired();
}

bool gc_is_initialized(void) { return g_gc.initialized; }

void gc_cleanup(void) {
    if (!g_gc.initialized) return;
    gc_core_stop_thread();
    gc_core_free_internal();
    gc_handle_array_free(&g_gcr.atom_handles);
    gc_handle_array_free(&g_gcr.weakmap_handles);
    gc_handle_array_free(&g_gcr.weakref_handles);
    gc_handle_array_free(&g_gcr.finrec_handles);
    gc_handle_array_free(&g_gcr.viewed_buffers);
    bool kept = gc_keep_heap();
    for (uint32_t i = 0; i < GC_MAX_REGIONS && !kept; i++) {
        GCRegion *r = &g_pool.regions[i];
        free(r->line_first);
        free(r->new_lines);
        free(r->mark_bits[0]);
        free(r->mark_bits[1]);
    }
    if (!kept) free(g_pool.regions);
    gc_core_free_retired();
    free(g_retired);
    g_retired = NULL;
    g_retired_cap = 0;
    free(g_core.contexts.items);
    free(g_core.finalizers.items);
    free(g_core.roots.items);
    if (!kept) {
        gc_os_release(g_pool.heap_reservation, GC_HEAP_RESERVE + GC_REGION_SIZE);
        gc_os_release(g_gc.alive, (size_t)GC_MAX_HANDLES / 8);
    }
    if (g_handle_history) {
        gc_os_release(g_handle_history, (size_t)GC_MAX_HANDLES * sizeof(GCHandleHistory));
        g_handle_history = NULL;
    }
#if GC_SOFTWARE_DIRTY
    if (!kept) gc_os_release(g_gc.cards, GC_HEAP_RESERVE >> GC_CARD_SHIFT);
#endif
    memset(&g_core, 0, sizeof(g_core));
    memset(&g_gc, 0, sizeof(g_gc));
}

/* The GC thread runs while a runtime is attached. */
void gc_set_runtime(JSRuntimeHandle rt) {
    if (rt == GC_HANDLE_NULL) {
        gc_core_stop_thread();
        g_gcr.rt = GC_HANDLE_NULL;
        return;
    }
    g_gcr.rt = rt;
    gc_core_start_thread();
}

void gc_background_stop(void) { gc_core_stop_thread(); }
JSRuntimeHandle gc_get_runtime(void) { return (JSRuntimeHandle)g_gcr.rt; }

/* (diagnostic) a word of an object in the heap pointing into [lo, hi): "type T off O" */
int gc_snap_find_pointer(uintptr_t lo, uintptr_t hi, char *out, size_t cap) {
    uint32_t hwm = atomic_load(&g_pool.region_hwm);
    for (uint32_t i = 1; i < hwm; i++) {
        GCRegion *r = &g_pool.regions[i];
        if (!gc_core_region_mine_live(r)) continue;   /* (another domain's, or not in use) */
        uint32_t st = atomic_load(&r->state);
        if (st == GC_RS_FREE || st == GC_RS_UNUSED || r->decommitted) continue;
        uint8_t *base = gc_core_region_start(r);
        uintptr_t top = atomic_load(&r->top);
        for (uintptr_t p = (uintptr_t)base; p + 8 <= top; p += 8) {
            uintptr_t v = *(const uintptr_t *)p;
            if (v < lo || v >= hi) continue;
            GCHeader *h = gc_core_object_containing((void *)p);
            snprintf(out, cap, "type %d off %ld size %zu", h ? (int)gc_header_type(h) : -1,
                     h ? (long)(p - (uintptr_t)gc_header_payload(h)) : -1L, h ? gc_header_payload_size(h) : (size_t)0);
            return 1;
        }
    }
    return 0;
}

size_t gc_used_bytes(void) {
    GCStats s;
    gc_get_stats(&s);
    return s.heap_used;
}

/* Live objects: the bits set in the liveness bitmap. */
uint32_t gc_get_handle_count(void) {
    uint32_t n = 0, words = (gc_handle_limit() + 63) / 64;
    for (uint32_t w = 0; w < words; w++)
        n += (uint32_t)__builtin_popcountll(atomic_load_explicit((_Atomic uint64_t *)&g_gc.alive[w], memory_order_relaxed));
    return n;
}

/* ============================================================================
 * GC-safe linked lists
 * ============================================================================ */

static inline GCListHead *gc_list_head_from_handle(GCHandle handle, size_t offset) {
    if (handle == GC_HANDLE_NULL) return NULL;
    void *ptr = gc_deref(handle);
    return ptr ? (GCListHead *)((uint8_t *)ptr + offset) : NULL;
}

void gc_list_add_between(GCHandle new_node, GCHandle prev, GCHandle next, size_t link_offset) {
    GCListHead *new_link = gc_list_head_from_handle(new_node, link_offset);
    if (!new_link) return;
    new_link->prev = prev;
    new_link->next = next;
    gc_dirty_slot(new_link);
    if (prev != GC_HANDLE_NULL) {
        GCListHead *prev_link = gc_list_head_from_handle(prev, link_offset);
        if (prev_link) {
            prev_link->next = new_node;
            gc_dirty_slot(&prev_link->next);
        }
    }
    if (next != GC_HANDLE_NULL) {
        GCListHead *next_link = gc_list_head_from_handle(next, link_offset);
        if (next_link) {
            next_link->prev = new_node;
            gc_dirty_slot(&next_link->prev);
        }
    }
}

void gc_list_add(GCHandle new_node, struct GCListHead *head, size_t link_offset) {
    if (!head || new_node == GC_HANDLE_NULL) return;
    GCHandle first = head->next;
    gc_list_add_between(new_node, GC_HANDLE_NULL, first, link_offset);
    head->next = new_node;
    if (head->prev == GC_HANDLE_NULL)
        head->prev = new_node;
    gc_dirty_slot(head);
}

void gc_list_add_tail(GCHandle new_node, struct GCListHead *head, size_t link_offset) {
    if (!head || new_node == GC_HANDLE_NULL) return;
    GCHandle last = head->prev;
    gc_list_add_between(new_node, last, GC_HANDLE_NULL, link_offset);
    head->prev = new_node;
    if (head->next == GC_HANDLE_NULL)
        head->next = new_node;
    gc_dirty_slot(head);
}

void gc_list_del(GCHandle node, struct GCListHead *head, size_t link_offset) {
    if (!head || node == GC_HANDLE_NULL) return;
    GCListHead *link = gc_list_head_from_handle(node, link_offset);
    if (!link) return;
    GCHandle prev = link->prev;
    GCHandle next = link->next;
    if (prev != GC_HANDLE_NULL) {
        GCListHead *prev_link = gc_list_head_from_handle(prev, link_offset);
        if (prev_link) {
            prev_link->next = next;
            gc_dirty_slot(&prev_link->next);
        }
    } else {
        head->next = next;
    }
    if (next != GC_HANDLE_NULL) {
        GCListHead *next_link = gc_list_head_from_handle(next, link_offset);
        if (next_link) {
            next_link->prev = prev;
            gc_dirty_slot(&next_link->prev);
        }
    } else {
        head->prev = prev;
    }
    gc_dirty_slot(head);
    link->prev = GC_HANDLE_NULL;
    link->next = GC_HANDLE_NULL;
}

void gc_list_add_tail_in_container(GCHandle new_node, GCHandle container,
                                   size_t list_offset, size_t link_offset) {
    if (container == GC_HANDLE_NULL || new_node == GC_HANDLE_NULL) return;
    GCListHead *head = (GCListHead *)((uint8_t *)gc_deref(container) + list_offset);
    gc_list_add_tail(new_node, head, link_offset);
}

void gc_list_del_in_container(GCHandle node, GCHandle container,
                              size_t list_offset, size_t link_offset) {
    if (container == GC_HANDLE_NULL || node == GC_HANDLE_NULL) return;
    GCListHead *head = (GCListHead *)((uint8_t *)gc_deref(container) + list_offset);
    gc_list_del(node, head, link_offset);
}

/* ============================================================================
 * GCDataArray (see quickjs_types.h)
 * ============================================================================ */

static bool data_array_resize(GCDataArray *arr, size_t elem_size, int new_count, JSGCObjectTypeEnum type)
{
    if (new_count <= arr->capacity) {
        /* Zero new elements when growing within capacity */
        if (new_count > arr->count) {
            uint8_t *p = (uint8_t *)GC_DATA_ARRAY_PTR(*arr, void);
            if (p) memset(p + elem_size * arr->count, 0, elem_size * (new_count - arr->count));
        }
        arr->count = new_count;
        return true;
    }
    /* Byte arrays are the compiler's scratch tables, dropped once a function
     * is compiled: they double, since every growth is a fresh copy on the GC
     * heap, where the spare room costs nothing for long. */
    int grown = type == JS_GC_OBJ_TYPE_BYTES ? arr->capacity * 2 : arr->capacity * 3 / 2;
    int new_cap = new_count > grown ? new_count : grown;
    if (new_cap < 4) new_cap = type == JS_GC_OBJ_TYPE_BYTES ? 8 : 4;

    GCHandle new_handle = gc_alloc(elem_size * new_cap, type);
    if (new_handle == GC_HANDLE_NULL) return false;
    uint8_t *new_data = (uint8_t *)gc_deref(new_handle);
    if (!new_data) return false;

    uint8_t *old_data = (uint8_t *)GC_DATA_ARRAY_PTR(*arr, void);
    if (old_data && arr->count > 0) {
        memcpy(new_data, old_data, elem_size * arr->count);
        gc_dirty_range(new_data, elem_size * arr->count);
    }

    arr->handle = new_handle;
    gc_dirty_slot(&arr->handle);
    arr->capacity = new_cap;
    arr->count = new_count;
    return true;
}
bool gc_data_array_resize(GCDataArray *arr, size_t elem_size, int new_count)
{
    return data_array_resize(arr, elem_size, new_count, JS_GC_OBJ_TYPE_DATA);
}

/* For elements without references (integers, atoms): the storage is BYTES,
 * so plain stores into it need no write barrier. */
bool gc_data_array_resize_bytes(GCDataArray *arr, size_t elem_size, int new_count)
{
    return data_array_resize(arr, elem_size, new_count, JS_GC_OBJ_TYPE_BYTES);
}

void *gc_data_array_prepare_push(GCDataArray *arr, size_t elem_size)
{
    if (!gc_data_array_resize(arr, elem_size, arr->count + 1))
        return NULL;
    uint8_t *p = (uint8_t *)GC_DATA_ARRAY_PTR(*arr, void);
    return p ? p + elem_size * (arr->count - 1) : NULL;
}

bool gc_data_array_push(GCDataArray *arr, size_t elem_size, const void *elem)
{
    void *slot = gc_data_array_prepare_push(arr, elem_size);
    if (!slot) return false;
    memcpy(slot, elem, elem_size);
    gc_dirty_range(slot, elem_size);
    return true;
}

/* ============================================================================
 * Heap snapshot (gc_snap_take / gc_snap_restore)
 * ============================================================================ */

typedef struct {
    GCRegion r;            /* its fields; the arrays it points to are the live region's */
    uint8_t *line_first;   /* GC_LINES, or NULL */
    uint64_t *mark[2];     /* BITMAP_WORDS each, or NULL */
    uint64_t *free_lines, *new_lines;   /* GC_LINE_WORDS, or NULL */
    uint8_t *mem;          /* the region's bytes [0, mem_n) */
    size_t mem_n;
} GCSnapRegion;

static struct {
    bool have;
    uint32_t hwm;
    GCSnapRegion *reg;
    uint64_t *alive;       /* hwm regions' words */
    uint8_t *cards;        /* hwm regions' cards */
    GCState gc;
    GCDomRegs dregs;
    GCRegion *pool_regions;
    GCCore core;
    GCHandle *arr[5];
    uint32_t arr_n[5];
    GCRegistryEntry *regs[3];
    uint32_t regs_n[3];
    uint32_t *recyc;
    uint32_t recyc_n;
} g_snap;

static JSHandleArray *snap_arrays(GCDomRegs *g, int k) {
    JSHandleArray *a[5] = { &g->atom_handles, &g->weakmap_handles, &g->weakref_handles, &g->finrec_handles, &g->viewed_buffers };
    return a[k];
}
static GCRegistry *snap_registry(GCCore *c, int k) {
    GCRegistry *a[3] = { &c->contexts, &c->finalizers, &c->roots };
    return a[k];
}

static void *snap_dup(const void *p, size_t n) {
    if (!p || !n) return NULL;
    void *q = malloc(n);
    if (q) memcpy(q, p, n);
    return q;
}

static void snap_free(void) {
    if (g_snap.reg) {
        for (uint32_t i = 0; i < g_snap.hwm; i++) {
            GCSnapRegion *x = &g_snap.reg[i];
            free(x->line_first); free(x->mark[0]); free(x->mark[1]);
            free(x->free_lines); free(x->new_lines); free(x->mem);
        }
        free(g_snap.reg);
    }
    free(g_snap.alive);
    free(g_snap.cards);
    for (int k = 0; k < 5; k++) free(g_snap.arr[k]);
    for (int k = 0; k < 3; k++) free(g_snap.regs[k]);
    free(g_snap.recyc);
    memset(&g_snap, 0, sizeof g_snap);
}

bool gc_snap_have(void) { return g_snap.have; }

bool gc_snap_take(void) {
    snap_free();
    if (g_handle_history || g_core.poison || g_core.trace_handle || g_retired_n) {
        fprintf(stderr, "[snapshot] heap: history %d poison %d trace %u retired %u" "\n", g_handle_history != NULL, g_core.poison, g_core.trace_handle, g_retired_n);
        return false;
    }
    uint32_t hwm = atomic_load(&g_pool.region_hwm);
    g_snap.reg = (GCSnapRegion *)calloc(hwm, sizeof(GCSnapRegion));
    if (!g_snap.reg) return false;
    g_snap.hwm = hwm;
    bool ok = true;
    for (uint32_t i = 1; i < hwm && ok; i++) {
        GCRegion *r = &g_pool.regions[i];
        GCSnapRegion *x = &g_snap.reg[i];
        uint32_t st = atomic_load(&r->state);
        if (st != GC_RS_FREE && st != GC_RS_UNUSED) {
            if (r->decommitted) { ok = false; break; }
            /* (hole pages it gave back: there again, zero as free space is) */
            if (r->pages_off_n) {
                if (!gc_os_commit(gc_core_region_start(r), GC_REGION_SIZE)) { ok = false; break; }
                atomic_fetch_sub_explicit(&g_pool.pages_decommitted, r->pages_off_n, memory_order_relaxed);
                memset(r->pages_off, 0, sizeof r->pages_off);
                r->pages_off_n = 0;
            }
        }
        x->r = *r;
        if (r->line_first) ok &= !!(x->line_first = (uint8_t *)snap_dup(r->line_first, GC_LINES));
        for (int k = 0; k < 2; k++)
            if (r->mark_bits[k]) ok &= !!(x->mark[k] = (uint64_t *)snap_dup(r->mark_bits[k], BITMAP_WORDS * sizeof(uint64_t)));
        if (r->free_lines) ok &= !!(x->free_lines = (uint64_t *)snap_dup(r->free_lines, GC_LINE_WORDS * sizeof(uint64_t)));
        if (r->new_lines) ok &= !!(x->new_lines = (uint64_t *)snap_dup(r->new_lines, GC_LINE_WORDS * sizeof(uint64_t)));
        if (st == GC_RS_FREE || st == GC_RS_UNUSED) continue;
        uint8_t *rb = gc_core_region_start(r);
        uintptr_t top = atomic_load(&r->top);
        /* (a humongous run's regions: whole; the others: up to their top) */
        size_t n = st == GC_RS_HUMONGOUS || st == GC_RS_HUMONGOUS_CONT || top <= (uintptr_t)rb ? GC_REGION_SIZE
                 : (size_t)(top - (uintptr_t)rb);
        if (n > GC_REGION_SIZE) n = GC_REGION_SIZE;
        x->mem_n = n;
        ok &= !!(x->mem = (uint8_t *)snap_dup(rb, n));
    }
    size_t aw = (size_t)hwm * ALIVE_REGION_WORDS;
    ok = ok && (g_snap.alive = (uint64_t *)snap_dup(g_gc.alive, aw * sizeof(uint64_t)));
#if GC_SOFTWARE_DIRTY
    size_t cn = ((size_t)hwm * GC_REGION_SIZE) >> GC_CARD_SHIFT;
    ok = ok && (g_snap.cards = (uint8_t *)snap_dup(g_gc.cards, cn));
#endif
    g_snap.gc = g_gc;
    g_snap.dregs = g_gcr;
    g_snap.pool_regions = g_pool.regions;
    g_snap.core = g_core;
    for (int k = 0; k < 5 && ok; k++) {
        JSHandleArray *a = snap_arrays(&g_gcr, k);
        g_snap.arr_n[k] = a->count;
        if (a->count) ok &= !!(g_snap.arr[k] = (GCHandle *)snap_dup(a->handles, a->count * sizeof(GCHandle)));
    }
    for (int k = 0; k < 3 && ok; k++) {
        GCRegistry *g = snap_registry(&g_core, k);
        g_snap.regs_n[k] = g->count;
        if (g->count) ok &= !!(g_snap.regs[k] = (GCRegistryEntry *)snap_dup(g->items, g->count * sizeof(GCRegistryEntry)));
    }
    g_snap.recyc_n = g_core.recyclable_n;
    if (ok && g_core.recyclable_n) ok &= !!(g_snap.recyc = (uint32_t *)snap_dup(g_core.recyclable, g_core.recyclable_n * sizeof(uint32_t)));
    if (!ok) { snap_free(); return false; }
    g_snap.have = true;
    return true;
}

/* Copy n bytes (or zeros when src is NULL) into *dst, made when missing. */
static bool snap_put(void **dst, const void *src, size_t n) {
    if (!*dst) {
        if (!src) return true;
        if (!(*dst = calloc(1, n))) return false;
    }
    if (src) memcpy(*dst, src, n);
    else memset(*dst, 0, n);
    return true;
}

static bool snap_put_handles(JSHandleArray *a, const GCHandle *src, uint32_t n) {
    if (a->capacity < n) {
        GCHandle *h = (GCHandle *)realloc(a->handles, n * sizeof(GCHandle));
        if (!h) return false;
        a->handles = h;
        a->capacity = n;
    }
    if (n) memcpy(a->handles, src, n * sizeof(GCHandle));
    a->count = n;
    return true;
}

static bool snap_put_registry(GCRegistry *g, const GCRegistryEntry *src, uint32_t n) {
    if (g->cap < n) {
        GCRegistryEntry *e = (GCRegistryEntry *)realloc(g->items, n * sizeof(GCRegistryEntry));
        if (!e) return false;
        g->items = e;
        g->cap = n;
    }
    if (n) memcpy(g->items, src, n * sizeof(GCRegistryEntry));
    g->count = n;
    return true;
}

bool gc_snap_restore(void) {
    if (!g_snap.have || !g_gc.initialized || g_kept.on) return false;
    uint32_t hwm = atomic_load(&g_pool.region_hwm);
    /* (the regions it names were committed in this heap: the high-water mark only rises) */
    if (hwm < g_snap.hwm || g_pool.regions != g_snap.pool_regions || g_gc.heap_base != g_snap.gc.heap_base) return false;
    /* Room for the bookkeeping first: from here on nothing fails. */
    for (int k = 0; k < 5; k++)
        if (!snap_put_handles(snap_arrays(&g_gcr, k), g_snap.arr[k], g_snap.arr_n[k])) return false;
    GCRegistry live_regs[3];
    for (int k = 0; k < 3; k++) {
        live_regs[k] = *snap_registry(&g_core, k);
        if (!snap_put_registry(&live_regs[k], g_snap.regs[k], g_snap.regs_n[k])) return false;
    }
    uint32_t *recyc = g_core.recyclable, recyc_cap = g_core.recyclable_cap;
    if (recyc_cap < g_snap.recyc_n) {
        uint32_t *n = (uint32_t *)realloc(recyc, g_snap.recyc_n * sizeof(uint32_t));
        if (!n) return false;
        recyc = n;
        recyc_cap = g_snap.recyc_n;
    }
    if (g_snap.recyc_n) memcpy(recyc, g_snap.recyc, g_snap.recyc_n * sizeof(uint32_t));
    for (uint32_t i = 1; i < hwm; i++) {
        GCRegion *r = &g_pool.regions[i];
        uint8_t *rb = gc_core_region_start(r);
        if (i < g_snap.hwm) {
            const GCSnapRegion *x = &g_snap.reg[i];
            uint32_t st = atomic_load(&x->r.state);
            bool in_use = st != GC_RS_FREE && st != GC_RS_UNUSED;
            /* (its memory there again, every page of it, when the snapshot has bytes in it) */
            if (in_use && (r->decommitted || r->pages_off_n) && !gc_os_commit(rb, GC_REGION_SIZE)) abort();
            if (in_use) {
                memcpy(rb, x->mem, x->mem_n);
                if (x->mem_n < GC_REGION_SIZE) memset(rb + x->mem_n, 0, GC_REGION_SIZE - x->mem_n);
            }
            GCRegion keep = *r;
            *r = x->r;
            r->line_first = keep.line_first;
            r->mark_bits[0] = keep.mark_bits[0];
            r->mark_bits[1] = keep.mark_bits[1];
            r->free_lines = keep.free_lines;
            r->new_lines = keep.new_lines;
            if (!snap_put((void **)&r->line_first, x->line_first, GC_LINES) ||
                !snap_put((void **)&r->mark_bits[0], x->mark[0], BITMAP_WORDS * sizeof(uint64_t)) ||
                !snap_put((void **)&r->mark_bits[1], x->mark[1], BITMAP_WORDS * sizeof(uint64_t)) ||
                !snap_put((void **)&r->free_lines, x->free_lines, GC_LINE_WORDS * sizeof(uint64_t)) ||
                !snap_put((void **)&r->new_lines, x->new_lines, GC_LINE_WORDS * sizeof(uint64_t)))
                abort();
            if (!in_use) {
                /* (free: as the page left its memory; zeroed when claimed, which
                 * wants every page there: hole pages given back come back) */
                r->decommitted = keep.decommitted;
                if (!keep.decommitted && keep.pages_off_n && !gc_os_commit(rb, GC_REGION_SIZE)) abort();
                memset(r->pages_off, 0, sizeof r->pages_off);
                r->pages_off_n = 0;
                bool live_free = atomic_load(&keep.state) == GC_RS_FREE;
                r->zeroed = live_free && keep.zeroed;
                r->used_before = true;
            } else {
                memset(r->pages_off, 0, sizeof r->pages_off);
                r->pages_off_n = 0;
                r->decommitted = false;
            }
        } else {
            /* (a region only the page used: free, as gc_take_kept_heap makes one) */
            r->space = 0;
            r->alloc_owner = GC_OWNER_NONE;
            r->humongous_head = r->humongous_count = 0;
            r->collecting = r->permanent = r->pinned = r->has_young = false;
            atomic_store(&r->top, 0);
            r->tams = r->safe_top = r->scan_top = 0;
            r->live_bytes = 0;
            atomic_store(&r->recycle_state, GC_RECYCLE_IDLE);
            atomic_store(&r->has_new_lines, false);
            r->in_recyclable = false;
            if (atomic_load(&r->state) != GC_RS_UNUSED) {
                atomic_store(&r->state, GC_RS_FREE);
                r->used_before = true;
                r->zeroed = false;
                if (!r->decommitted && r->pages_off_n) {
                    if (!gc_os_commit(rb, GC_REGION_SIZE)) abort();
                    memset(r->pages_off, 0, sizeof r->pages_off);
                    r->pages_off_n = 0;
                }
            }
        }
    }
    /* The liveness bits and cards: the snapshot's regions', zero above. */
    memcpy(g_gc.alive, g_snap.alive, (size_t)g_snap.hwm * ALIVE_REGION_WORDS * sizeof(uint64_t));
    memset(g_gc.alive + (size_t)g_snap.hwm * ALIVE_REGION_WORDS, 0, (size_t)(hwm - g_snap.hwm) * ALIVE_REGION_WORDS * sizeof(uint64_t));
#if GC_SOFTWARE_DIRTY
    size_t cs = ((size_t)g_snap.hwm * GC_REGION_SIZE) >> GC_CARD_SHIFT, ch = ((size_t)hwm * GC_REGION_SIZE) >> GC_CARD_SHIFT;
    memcpy(g_gc.cards, g_snap.cards, cs);
    memset(g_gc.cards + cs, 0, ch - cs);
#endif
    /* GCState: the snapshot's, over the live arrays. */
    {
        GCState live = g_gc;
        g_gc = g_snap.gc;
        g_gc.alive = live.alive;
        g_gc.heap_base = live.heap_base;
        g_gc.heap_reserved = live.heap_reserved;
        g_gc.cards = live.cards;
        GCDomRegs live_r = g_gcr;
        g_gcr = g_snap.dregs;
        for (int k = 0; k < 5; k++) *snap_arrays(&g_gcr, k) = *snap_arrays(&live_r, k);
        g_gcr.weak_step_active = false;
        g_gc.initialized = true;
        atomic_store(&g_gc.handle_limit, hwm * GC_REGION_HANDLES);
    }
    /* GCCore: the snapshot's, with what is the process's kept. */
    {
        GCCore live;
        memcpy(&live, &g_core, sizeof live);
        memcpy(&g_core, &g_snap.core, sizeof g_core);
        g_core.log_level = live.log_level;
        g_core.trace_handle = live.trace_handle;
        g_core.poison = live.poison;
        g_core.js_thread_id = live.js_thread_id;
        g_core.holes = live.holes;
        g_core.config = live.config;
        g_core.nursery_enabled = false;     /* (the GC thread sets it when it starts) */
        for (int k = 0; k < 3; k++) *snap_registry(&g_core, k) = live_regs[k];
        g_core.recyclable = recyc;
        g_core.recyclable_cap = recyc_cap;
        g_core.recyclable_n = g_snap.recyc_n;
        atomic_flag_clear(&g_core.recyclable_lock);
        atomic_store(&g_core.cycle_active, false);
        uint32_t in_use = 0, free_committed = 0, pages_off = 0;
        for (uint32_t i = 1; i < hwm; i++) {
            GCRegion *r = &g_pool.regions[i];
            uint32_t st = atomic_load(&r->state);
            if (gc_core_region_in_use(st)) in_use++;
            if (st == GC_RS_FREE && !r->decommitted) free_committed++;
            pages_off += r->pages_off_n;
        }
        atomic_store(&g_pool.region_hwm, hwm);
        atomic_store(&g_pool.regions_in_use, in_use);
        atomic_store(&g_pool.regions_committed, hwm - 1);
        atomic_store(&g_pool.free_committed, free_committed);
        atomic_store(&g_pool.pages_decommitted, pages_off);
    }
    g_domains[0].epoch = gc_tl_epoch = __atomic_add_fetch(&g_gc_epoch, 1, __ATOMIC_SEQ_CST);
    return true;
}
