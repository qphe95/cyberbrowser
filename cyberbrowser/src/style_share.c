/* Shared styles (style_share.h).
 *
 * All shared styles live in one reserved address range, committed a chunk
 * at a time, so whether a pointer is one is a range check any thread can
 * make while another adds chunks. */
#include "style_share.h"
#include "css_layout.h"
#include "cyber_env.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#define SZ sizeof(LayoutStyle)
enum { CH = 64 };                       /* styles per chunk */
#define MAX_CHUNKS 4096                  /* (262,144 styles, 1 GB of address space reserved) */

typedef struct Chunk {
    uint64_t hash[CH];
    _Atomic int ref[CH];
    unsigned char used[CH];
} Chunk;

static unsigned char *g_base;           /* the reserved range */
static size_t g_chunk_bytes;            /* CH styles, rounded up to pages */
static Chunk *g_ch[MAX_CHUNKS];
static _Atomic int g_nch;
static uint32_t *g_tab;                 /* open addressing: entry id + 1 (0 empty) */
static uint32_t g_tabcap;
static uint32_t *g_free;
static int g_nfree, g_freecap;
static int g_live;
static _Atomic int g_zero;              /* references dropped to 0 since the last sweep (roughly) */
static int g_ro = -1;
static bool g_open;
/* (interning, sweeping and opening: one thread at a time; two documents may be styled at once) */
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

static uint64_t style_hash(const unsigned char *p)
{
    uint64_t h = 1469598103934665603ull, h1 = 0x243F6A8885A308D3ull, h2 = 0x13198A2E03707344ull, h3 = 0xA4093822299F31D0ull;
    size_t i = 0;
    for (; i + 32 <= SZ; i += 32) {
        uint64_t w0, w1, w2, w3;
        memcpy(&w0, p + i, 8); memcpy(&w1, p + i + 8, 8); memcpy(&w2, p + i + 16, 8); memcpy(&w3, p + i + 24, 8);
        h = (h ^ w0) * 0x9E3779B97F4A7C15ull;
        h1 = (h1 ^ w1) * 0x9E3779B97F4A7C15ull;
        h2 = (h2 ^ w2) * 0x9E3779B97F4A7C15ull;
        h3 = (h3 ^ w3) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 29; h1 ^= h1 >> 29; h2 ^= h2 >> 29; h3 ^= h3 >> 29;
    }
    for (; i < SZ; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    h = (h ^ (h1 * 0xC2B2AE3D27D4EB4Full) ^ (h2 * 0x165667B19E3779F9ull) ^ (h3 * 0x27D4EB2F165667C5ull)) * 0x9E3779B97F4A7C15ull;
    h ^= h >> 32;
    return h | 1;
}

static inline unsigned char *chunk_mem(int ci) { return g_base + (size_t)ci * g_chunk_bytes; }
static inline unsigned char *entry_mem(uint32_t id) { return chunk_mem((int)(id / CH)) + (size_t)(id % CH) * SZ; }

/* (entry id of p, or -1: not inside a shared style) */
static inline int64_t entry_of(const void *p)
{
    const unsigned char *b = g_base;
    if (!b || (const unsigned char *)p < b) return -1;
    size_t off = (size_t)((const unsigned char *)p - b);
    size_t ci = off / g_chunk_bytes, in = off % g_chunk_bytes;
    if (ci >= (size_t)atomic_load_explicit(&g_nch, memory_order_acquire) || in >= (size_t)CH * SZ) return -1;
    return (int64_t)(ci * CH + in / SZ);
}

bool style_share_is(const void *p) { return p && entry_of(p) >= 0; }

/* ---- CYBER_STYLE_RO: who writes into a shared style ---- */
#ifdef _WIN32
static void chunk_protect(int ci, bool ro)
{
    DWORD old;
    VirtualProtect(chunk_mem(ci), g_chunk_bytes, ro ? PAGE_READONLY : PAGE_READWRITE, &old);
}
static void all_protect(bool ro)
{
    int n = atomic_load(&g_nch);
    if (n) { DWORD old; VirtualProtect(g_base, (size_t)n * g_chunk_bytes, ro ? PAGE_READONLY : PAGE_READWRITE, &old); }
}
static uintptr_t g_ro_seen[4096];
static int g_ro_nseen;
static __thread int t_ro_step = -1;   /* (a chunk opened for one instruction: protected again after it) */
static LONG CALLBACK style_ro_handler(EXCEPTION_POINTERS *e)
{
    EXCEPTION_RECORD *r = e->ExceptionRecord;
    if (r->ExceptionCode == EXCEPTION_SINGLE_STEP && t_ro_step >= 0) {
        if (!g_open) chunk_protect(t_ro_step, true);
        t_ro_step = -1;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2)
        return EXCEPTION_CONTINUE_SEARCH;
    const void *addr = (const void *)r->ExceptionInformation[1];
    int64_t id = r->ExceptionInformation[0] == 1 ? entry_of(addr) : -1;
    uintptr_t base = (uintptr_t)GetModuleHandleA(NULL);
    if (id < 0) {
        fprintf(stderr, "[style-ro] other fault: exe+0x%llx at %p\n", (unsigned long long)((uintptr_t)r->ExceptionAddress - base), addr);
        fflush(stderr);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    uintptr_t rip = (uintptr_t)r->ExceptionAddress;
    bool seen = false;
    for (int i = 0; i < g_ro_nseen; i++) if (g_ro_seen[i] == rip) { seen = true; break; }
    if (!seen) {
        if (g_ro_nseen < 4096) g_ro_seen[g_ro_nseen++] = rip;
        uintptr_t ret = *(const uintptr_t *)(uintptr_t)e->ContextRecord->Rsp;   /* (a library copy: who called it) */
        fprintf(stderr, "[style-ro] write into a shared style: exe+0x%llx, field offset %d (return exe+0x%llx)\n",
                (unsigned long long)(rip - base), (int)((uintptr_t)addr - (uintptr_t)entry_mem((uint32_t)id)),
                (unsigned long long)(ret - base));
        fflush(stderr);
    }
    chunk_protect((int)(id / CH), false);   /* (let this one write through, then protect it again) */
    t_ro_step = (int)(id / CH);
    e->ContextRecord->EFlags |= 0x100;   /* (trap after the instruction) */
    return EXCEPTION_CONTINUE_EXECUTION;
}
#endif

static bool ro_on(void)
{
    if (g_ro < 0) {
        const char *e = cyber_getenv("CYBER_STYLE_RO");
        g_ro = e && e[0] && e[0] != '0';
#ifdef _WIN32
        if (g_ro) AddVectoredExceptionHandler(1, style_ro_handler);
#else
        g_ro = 0;
#endif
    }
    return g_ro;
}

static bool reserve(void)
{
    if (g_base) return true;
    size_t pg = 4096;
#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    if (si.dwPageSize) pg = si.dwPageSize;
#endif
    g_chunk_bytes = ((size_t)CH * SZ + pg - 1) / pg * pg;
    size_t total = (size_t)MAX_CHUNKS * g_chunk_bytes;
#ifdef _WIN32
    g_base = (unsigned char *)VirtualAlloc(NULL, total, MEM_RESERVE, PAGE_NOACCESS);
#else
    void *m = mmap(NULL, total, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    g_base = m == MAP_FAILED ? NULL : (unsigned char *)m;
#endif
    return g_base != NULL;
}

static bool chunk_new(void)
{
    ro_on();
    if (!reserve()) return false;
    int ci = atomic_load(&g_nch);
    if (ci >= MAX_CHUNKS) return false;
    if (g_freecap < (ci + 1) * CH) {   /* (room for every id: a sweep may free all of them) */
        int nc = g_freecap ? g_freecap * 2 : 256;
        while (nc < (ci + 1) * CH) nc *= 2;
        uint32_t *f = (uint32_t *)realloc(g_free, (size_t)nc * sizeof(*f));
        if (!f) return false;
        g_free = f;
        g_freecap = nc;
    }
    Chunk *c = (Chunk *)calloc(1, sizeof(Chunk));
    if (!c) return false;
#ifdef _WIN32
    if (!VirtualAlloc(chunk_mem(ci), g_chunk_bytes, MEM_COMMIT, PAGE_READWRITE)) { free(c); return false; }
#else
    if (mprotect(chunk_mem(ci), g_chunk_bytes, PROT_READ | PROT_WRITE) != 0) { free(c); return false; }
#endif
    g_ch[ci] = c;
    atomic_store_explicit(&g_nch, ci + 1, memory_order_release);
    for (int k = CH - 1; k >= 0; k--) g_free[g_nfree++] = (uint32_t)(ci * CH + k);
    return true;
}

static bool tab_grow(uint32_t need)
{
    uint32_t cap = 1024;
    while (cap < 2 * need) cap <<= 1;
    if (cap <= g_tabcap && g_tab) {
        memset(g_tab, 0, (size_t)g_tabcap * sizeof(*g_tab));
    } else {
        uint32_t *t = (uint32_t *)calloc(cap, sizeof(*t));
        if (!t) return false;
        free(g_tab);
        g_tab = t;
        g_tabcap = cap;
    }
    int n = atomic_load(&g_nch);
    for (int ci = 0; ci < n; ci++) {
        Chunk *c = g_ch[ci];
        for (int k = 0; k < CH; k++) {
            if (!c->used[k]) continue;
            uint32_t at = (uint32_t)c->hash[k] & (g_tabcap - 1);
            while (g_tab[at]) at = (at + 1) & (g_tabcap - 1);
            g_tab[at] = (uint32_t)(ci * CH + k) + 1;
        }
    }
    return true;
}

static void sweep(void)
{
    int freed = 0, n = atomic_load(&g_nch);
    for (int ci = 0; ci < n; ci++) {
        Chunk *c = g_ch[ci];
        for (int k = 0; k < CH; k++) {
            if (!c->used[k] || atomic_load_explicit(&c->ref[k], memory_order_relaxed) > 0) continue;
            c->used[k] = 0;
            if (g_ro) memset(chunk_mem(ci) + (size_t)k * SZ, 0xA5, SZ);   /* (a read after the free shows) */
            g_free[g_nfree++] = (uint32_t)(ci * CH + k);
            freed++;
        }
    }
    g_live -= freed;
    if (freed) tab_grow((uint32_t)g_live + 1);
}

void style_share_begin(void)
{
    ro_on();
    pthread_mutex_lock(&g_mu);
    g_open = true;
#ifdef _WIN32
    if (g_ro) all_protect(false);
#endif
    pthread_mutex_unlock(&g_mu);
}

void style_share_end(void)
{
    pthread_mutex_lock(&g_mu);
    /* (swept here, once the pass's boxes all hold their styles: before, a text style's only
     * holder can be the pass's array, already let go, with boxes pointing at it still) */
    int z = atomic_exchange(&g_zero, 0);
    if (z >= 64 && 4 * z >= g_live) sweep();
    else atomic_fetch_add(&g_zero, z);
    g_open = false;
#ifdef _WIN32
    if (g_ro) all_protect(true);
#endif
    pthread_mutex_unlock(&g_mu);
}

static LayoutStyle *intern_locked(const LayoutStyle *s, uint64_t h);
LayoutStyle *style_share_intern(const LayoutStyle *s)
{
    if (!s) return NULL;
    if (style_share_is(s)) { style_share_ref(s); return (LayoutStyle *)s; }
    uint64_t h = style_hash((const unsigned char *)s);   /* (outside the lock: the style pass's threads intern at once) */
    pthread_mutex_lock(&g_mu);
    LayoutStyle *r = intern_locked(s, h);
    pthread_mutex_unlock(&g_mu);
    return r;
}

static LayoutStyle *intern_locked(const LayoutStyle *s, uint64_t h)
{
    if (g_tabcap) {
        for (uint32_t at = (uint32_t)h & (g_tabcap - 1); g_tab[at]; at = (at + 1) & (g_tabcap - 1)) {
            uint32_t id = g_tab[at] - 1;
            Chunk *c = g_ch[id / CH];
            int k = (int)(id % CH);
            if (c->hash[k] != h || memcmp(entry_mem(id), s, SZ) != 0) continue;
            atomic_fetch_add_explicit(&c->ref[k], 1, memory_order_relaxed);
            return (LayoutStyle *)entry_mem(id);
        }
    }
    if (!g_nfree && !chunk_new()) return NULL;
    if (2 * ((uint32_t)g_live + 1) > g_tabcap && !tab_grow((uint32_t)g_live + 1)) return NULL;
    uint32_t id = g_free[--g_nfree];
    Chunk *c = g_ch[id / CH];
    int k = (int)(id % CH);
    unsigned char *m = entry_mem(id);
#ifdef _WIN32
    if (g_ro) chunk_protect((int)(id / CH), false);
#endif
    memcpy(m, s, SZ);
#ifdef _WIN32
    if (g_ro && !g_open) chunk_protect((int)(id / CH), true);
#endif
    c->hash[k] = h;
    c->used[k] = 1;
    atomic_store_explicit(&c->ref[k], 1, memory_order_relaxed);
    g_live++;
    uint32_t at = (uint32_t)h & (g_tabcap - 1);
    while (g_tab[at]) at = (at + 1) & (g_tabcap - 1);
    g_tab[at] = id + 1;
    return (LayoutStyle *)m;
}

void style_share_ref(const LayoutStyle *s)
{
    int64_t id = entry_of(s);
    if (id >= 0) atomic_fetch_add_explicit(&g_ch[id / CH]->ref[id % CH], 1, memory_order_relaxed);
}

void style_share_unref(const LayoutStyle *s)
{
    int64_t id = entry_of(s);
    if (id < 0) return;
    _Atomic int *r = &g_ch[id / CH]->ref[id % CH];
    int was = atomic_fetch_sub_explicit(r, 1, memory_order_relaxed);
    if (was == 1) atomic_fetch_add_explicit(&g_zero, 1, memory_order_relaxed);
    else if (was <= 0) {
        atomic_fetch_add_explicit(r, 1, memory_order_relaxed);   /* (more drops than references: keep it, say so) */
        static _Atomic int warned;
        if (!atomic_exchange(&warned, 1)) fprintf(stderr, "[style-share] a shared style dropped more often than held\n");
    }
}

bool style_share_live(const void *p)
{
    int64_t id = entry_of(p);
    if (id < 0) return false;
    Chunk *c = g_ch[id / CH];
    return c->used[id % CH] && atomic_load_explicit(&c->ref[id % CH], memory_order_relaxed) > 0;
}

void style_share_stats(size_t *live, size_t *bytes)
{
    if (live) *live = (size_t)g_live;
    if (bytes) *bytes = (size_t)atomic_load(&g_nch) * g_chunk_bytes;
}
