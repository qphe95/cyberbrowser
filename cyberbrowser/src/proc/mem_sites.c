/* CYBER_MEM_SITES=1 (diagnostics): the C heap's live blocks by the call
 * stack that allocated them.  cb_tab is linked with --wrap=malloc,free,
 * calloc,realloc; with the variable unset each call is one predictable
 * branch on top of the CRT's.  Tracked: a block's pointer -> its size and
 * site (the first 5 return addresses), in tables committed only when on.
 * mem_sites_report() prints the sites holding the most live bytes, as
 * offsets from the image base (addr2line -e cb_tab.exe 0x140000000+off). */
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

void *__real_malloc(size_t n);
void __real_free(void *p);
void *__real_calloc(size_t a, size_t b);
void *__real_realloc(void *p, size_t n);

enum { SITE_DEPTH = 8, SITE_N = 1 << 16, BLK_N = 1 << 24 };
typedef struct { void *pc[SITE_DEPTH]; uint64_t bytes, count, total; } Site;
typedef struct { void *p; uint32_t site; uint32_t size; } Blk;

static volatile LONG g_state = -1;   /* -1 unknown, 0 off, 1 on */
static SRWLOCK g_lock = SRWLOCK_INIT;
static Site *g_sites;
static Blk *g_blks;
static uint32_t g_nblk;
static __thread int t_in;

static int on(void) {
    LONG s = g_state;
    if (s >= 0) return s;
    char v[8];
    DWORD n = GetEnvironmentVariableA("CYBER_MEM_SITES", v, sizeof(v));
    int want = n > 0 && n < sizeof(v) && v[0] != '0';
    if (want) {
        g_sites = (Site *)VirtualAlloc(NULL, sizeof(Site) * SITE_N, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        g_blks = (Blk *)VirtualAlloc(NULL, sizeof(Blk) * (size_t)BLK_N, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!g_sites || !g_blks) want = 0;
    }
    InterlockedExchange(&g_state, want);
    return want;
}

static inline uint32_t hptr(void *p) {
    uint64_t x = (uint64_t)(uintptr_t)p;
    x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33;
    return (uint32_t)x;
}

static uint32_t site_of(void **pc) {
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < SITE_DEPTH; i++) { h ^= (uint64_t)(uintptr_t)pc[i]; h *= 1099511628211ull; }
    uint32_t i = (uint32_t)(h ^ (h >> 32)) & (SITE_N - 1);
    for (uint32_t k = 0; k < SITE_N; k++, i = (i + 1) & (SITE_N - 1)) {
        Site *s = &g_sites[i];
        if (!s->pc[0]) { memcpy(s->pc, pc, sizeof(s->pc)); return i; }
        if (!memcmp(s->pc, pc, sizeof(s->pc))) return i;
    }
    return 0;
}

static void blk_del_locked(void *p) {
    uint32_t i = hptr(p) & (BLK_N - 1);
    for (;;) {
        Blk *b = &g_blks[i];
        if (!b->p) return;
        if (b->p == p) {
            Site *s = &g_sites[b->site];
            s->bytes -= b->size;
            s->count--;
            /* backward-shift delete */
            uint32_t j = i;
            for (;;) {
                j = (j + 1) & (BLK_N - 1);
                if (!g_blks[j].p) break;
                uint32_t k = hptr(g_blks[j].p) & (BLK_N - 1);
                if ((j > i && (k <= i || k > j)) || (j < i && (k <= i && k > j))) { g_blks[i] = g_blks[j]; i = j; }
            }
            g_blks[i].p = NULL;
            g_nblk--;
            return;
        }
        i = (i + 1) & (BLK_N - 1);
    }
}

static void track(void *p, size_t n) {
    if (!p || t_in) return;
    t_in = 1;
    void *pc[SITE_DEPTH + 2] = { 0 };
    RtlCaptureStackBackTrace(2, SITE_DEPTH, pc, NULL);
    AcquireSRWLockExclusive(&g_lock);
    blk_del_locked(p);
    if (g_nblk < BLK_N - BLK_N / 4) {
        uint32_t si = site_of(pc);
        uint32_t i = hptr(p) & (BLK_N - 1);
        while (g_blks[i].p) i = (i + 1) & (BLK_N - 1);
        g_blks[i].p = p;
        g_blks[i].site = si;
        g_blks[i].size = n > 0xffffffffu ? 0xffffffffu : (uint32_t)n;
        g_sites[si].bytes += g_blks[i].size;
        g_sites[si].count++;
        g_sites[si].total++;
        g_nblk++;
    }
    ReleaseSRWLockExclusive(&g_lock);
    t_in = 0;
}

static void untrack(void *p) {
    if (!p || t_in) return;
    AcquireSRWLockExclusive(&g_lock);
    blk_del_locked(p);
    ReleaseSRWLockExclusive(&g_lock);
}

void *__wrap_malloc(size_t n) {
    void *p = __real_malloc(n);
    if (__builtin_expect(g_state != 0, 0) && on()) track(p, n);
    return p;
}
void *__wrap_calloc(size_t a, size_t b) {
    void *p = __real_calloc(a, b);
    if (__builtin_expect(g_state != 0, 0) && on()) track(p, a * b);
    return p;
}
void *__wrap_realloc(void *q, size_t n) {
    if (__builtin_expect(g_state != 0, 0) && on()) {
        untrack(q);
        void *p = __real_realloc(q, n);
        if (p) track(p, n);
        else if (q && n) track(q, n);   /* (failed: q still live; its size unknown, n close enough) */
        return p;
    }
    return __real_realloc(q, n);
}
void __wrap_free(void *p) {
    if (__builtin_expect(g_state != 0, 0) && on()) untrack(p);
    __real_free(p);
}

static int cmp_site(const void *a, const void *b) {
    uint64_t x = (*(Site *const *)a)->bytes, y = (*(Site *const *)b)->bytes;
    return x < y ? 1 : x > y ? -1 : 0;
}

/* The top sites by live bytes; also the top by the first frame alone (the
 * immediate caller), so a shared helper's callers add up. */
void mem_sites_report(FILE *f, int top) {
    if (g_state != 1) return;
    static Site *order[SITE_N];
    int n = 0;
    uint64_t sum = 0;
    AcquireSRWLockExclusive(&g_lock);
    t_in = 1;
    for (int i = 0; i < SITE_N; i++) if (g_sites[i].pc[0] && g_sites[i].bytes) { order[n++] = &g_sites[i]; sum += g_sites[i].bytes; }
    qsort(order, n, sizeof(order[0]), cmp_site);
    uintptr_t base = (uintptr_t)GetModuleHandleA(NULL);
    fprintf(f, "[mem sites] %u live blocks, %.1f MB in %d sites\n", g_nblk, sum / 1048576.0, n);
    for (int i = 0; i < n && i < top; i++) {
        Site *s = order[i];
        fprintf(f, "[mem sites] %8.2f MB %8llu blocks (%llu made):", s->bytes / 1048576.0, (unsigned long long)s->count,
                (unsigned long long)s->total);
        for (int k = 0; k < SITE_DEPTH && s->pc[k]; k++) {
            uintptr_t a = (uintptr_t)s->pc[k];
            if (a >= base && a < base + 0x10000000) fprintf(f, " 0x%llx", (unsigned long long)(a - base + 0x140000000ull));
            else fprintf(f, " ext");
        }
        fprintf(f, "\n");
    }
    t_in = 0;
    ReleaseSRWLockExclusive(&g_lock);
    fflush(f);
}

/* strdup is the CRT's (its malloc not the wrapped one): made here instead,
 * so its blocks are tracked too. */
char *__wrap_strdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = (char *)__wrap_malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}
char *__wrap__strdup(const char *s) { return __wrap_strdup(s); }
