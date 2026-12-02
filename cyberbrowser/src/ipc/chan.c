/* chan.c - libchan (chan.h). */
#include "chan.h"

#include <string.h>

/* One direction.  The producer owns tail, the consumer owns head and
 * waiting (the consumer is about to sleep); each in its own cache line. */
typedef struct ChanRing {
    uint64_t tail;
    uint8_t pad0[56];
    uint64_t head;
    uint8_t pad1[56];
    uint32_t waiting;
    uint8_t pad2[60];
} ChanRing;

struct ChanShared {
    uint32_t magic;
    uint32_t ring_bytes;
    uint32_t arena_bytes;           /* the transfer arena after the rings (0: none) */
    uint32_t pool_bytes;            /* the frame pool after the arena, from a 64 KB boundary (0: none) */
    uint8_t pad[48];
    ChanRing ring[2];
    uint64_t arena_done;            /* the arena's consumer's mark (chan_arena_done) */
    uint8_t pad3[56];
};

static size_t section_bytes(uint32_t ring_bytes, uint32_t arena_bytes) {
    return sizeof(ChanShared) + 2 * (size_t)ring_bytes + arena_bytes;
}
/* (the pool's place: the first 64 KB boundary past the arena) */
static size_t pool_at(uint32_t ring_bytes, uint32_t arena_bytes) {
    return (section_bytes(ring_bytes, arena_bytes) + 65535) & ~(size_t)65535;
}
static size_t all_bytes(uint32_t ring_bytes, uint32_t arena_bytes, uint32_t pool_bytes) {
    return pool_bytes ? pool_at(ring_bytes, arena_bytes) + pool_bytes : section_bytes(ring_bytes, arena_bytes);
}

static bool map(Chan *c, uint32_t ring_bytes, uint32_t arena_bytes, uint32_t pool_bytes) {
    c->sh = (ChanShared *)MapViewOfFile(c->section, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
                                        all_bytes(ring_bytes, arena_bytes, pool_bytes));
    if (!c->sh) return false;
    c->ring_bytes = ring_bytes;
    c->data[0] = (uint8_t *)(c->sh + 1);
    c->data[1] = c->data[0] + ring_bytes;
    c->arena_bytes = arena_bytes;
    c->arena = arena_bytes ? c->data[1] + ring_bytes : NULL;
    c->pool_bytes = pool_bytes;
    c->pool = pool_bytes ? (uint8_t *)c->sh + pool_at(ring_bytes, arena_bytes) : NULL;
    return true;
}

/* (an arena's size as a peer may state it: a multiple of 64 KB, at most CHAN_ARENA_MAX) */
static bool arena_size_ok(uint32_t arena_bytes) {
    return arena_bytes <= CHAN_ARENA_MAX && arena_bytes % 65536u == 0;
}
static bool pool_size_ok(uint32_t pool_bytes) {
    return pool_bytes <= CHAN_POOL_MAX && pool_bytes % 65536u == 0;
}

bool chan_create(Chan *c, uint32_t ring_bytes) {
    return chan_create_arena(c, ring_bytes, 0);
}

bool chan_create_arena(Chan *c, uint32_t ring_bytes, uint32_t arena_bytes) {
    return chan_create_pool(c, ring_bytes, arena_bytes, 0);
}

bool chan_create_pool(Chan *c, uint32_t ring_bytes, uint32_t arena_bytes, uint32_t pool_bytes) {
    memset(c, 0, sizeof(*c));
    if (!chan_ring_header_ok(CHAN_MAGIC, ring_bytes) || !arena_size_ok(arena_bytes) || !pool_size_ok(pool_bytes)) return false;
    size_t bytes = all_bytes(ring_bytes, arena_bytes, pool_bytes);
    /* (with a pool: reserved, the rings and the arena committed here, the pool as its users write it) */
    c->section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE | (pool_bytes ? SEC_RESERVE : 0),
                                    (DWORD)((uint64_t)bytes >> 32), (DWORD)bytes, NULL);
    c->ev[0] = CreateEventW(NULL, FALSE, FALSE, NULL);
    c->ev[1] = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!c->section || !c->ev[0] || !c->ev[1] || !map(c, ring_bytes, arena_bytes, pool_bytes) ||
        (pool_bytes && !VirtualAlloc(c->sh, section_bytes(ring_bytes, arena_bytes), MEM_COMMIT, PAGE_READWRITE))) {
        chan_close(c);
        return false;
    }
    c->sh->magic = CHAN_MAGIC;
    c->sh->ring_bytes = ring_bytes;
    c->sh->arena_bytes = arena_bytes;
    c->sh->pool_bytes = pool_bytes;
    c->side = 0;
    return true;
}

bool chan_attach(Chan *c, HANDLE section, HANDLE ev0, HANDLE ev1, int side) {
    memset(c, 0, sizeof(*c));
    c->section = section;
    c->ev[0] = ev0;
    c->ev[1] = ev1;
    c->side = side ? 1 : 0;
    /* Map the header first to learn the ring size, then the whole section.
     * The peer can rewrite the header at any time: each field is read once,
     * into a private copy, which the proved chan_ring_header_ok checks.  From
     * then on only that copy (c->ring_bytes) sizes the rings; the shared
     * header is never read again. */
    ChanShared *probe = (ChanShared *)MapViewOfFile(section, FILE_MAP_READ, 0, 0, sizeof(ChanShared));
    if (!probe) return false;
    uint32_t magic = __atomic_load_n(&probe->magic, __ATOMIC_RELAXED);
    uint32_t ring_bytes = __atomic_load_n(&probe->ring_bytes, __ATOMIC_RELAXED);
    uint32_t arena_bytes = __atomic_load_n(&probe->arena_bytes, __ATOMIC_RELAXED);   /* (once, as the others) */
    uint32_t pool_bytes = __atomic_load_n(&probe->pool_bytes, __ATOMIC_RELAXED);
    UnmapViewOfFile(probe);
    if (!chan_ring_header_ok(magic, ring_bytes) || !arena_size_ok(arena_bytes) || !pool_size_ok(pool_bytes)) return false;
    return map(c, ring_bytes, arena_bytes, pool_bytes);
}

uint8_t *chan_pool(Chan *c, uint32_t *bytes) {
    *bytes = c->sh ? c->pool_bytes : 0;
    return c->sh ? c->pool : NULL;
}

bool chan_pool_commit(Chan *c, uint32_t off, uint32_t n) {
    if (!c->pool || n == 0 || off > c->pool_bytes || n > c->pool_bytes - off) return false;
    return VirtualAlloc(c->pool + off, n, MEM_COMMIT, PAGE_READWRITE) != NULL;
}

bool chan_pool_committed(Chan *c, uint32_t off, uint32_t n) {
    if (!c->pool || off > c->pool_bytes || n > c->pool_bytes - off) return false;
    uint8_t *p = c->pool + off, *end = p + n;
    while (p < end) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery(p, &mi, sizeof(mi)) || mi.State != MEM_COMMIT || mi.RegionSize == 0) return false;
        p = (uint8_t *)mi.BaseAddress + mi.RegionSize;
    }
    return true;
}

uint8_t *chan_arena(Chan *c, uint32_t *bytes) {
    *bytes = c->sh ? c->arena_bytes : 0;
    return c->sh ? c->arena : NULL;
}

uint64_t chan_arena_done(Chan *c) {
    return c->sh ? __atomic_load_n(&c->sh->arena_done, __ATOMIC_ACQUIRE) : 0;
}

void chan_arena_set_done(Chan *c, uint64_t mark) {
    if (c->sh) __atomic_store_n(&c->sh->arena_done, mark, __ATOMIC_RELEASE);
}

void chan_close(Chan *c) {
    if (c->sh) UnmapViewOfFile(c->sh);
    if (c->section) CloseHandle(c->section);
    if (c->ev[0]) CloseHandle(c->ev[0]);
    if (c->ev[1]) CloseHandle(c->ev[1]);
    memset(c, 0, sizeof(*c));
}

void chan_inheritable(Chan *c, bool on) {
    DWORD f = on ? HANDLE_FLAG_INHERIT : 0;
    SetHandleInformation(c->section, HANDLE_FLAG_INHERIT, f);
    SetHandleInformation(c->ev[0], HANDLE_FLAG_INHERIT, f);
    SetHandleInformation(c->ev[1], HANDLE_FLAG_INHERIT, f);
}

/* The rings' contents are chan_ring.c's; this side reads each shared counter
 * once and hands the values over. */

bool chan_send(Chan *c, uint16_t type, const void *payload, uint32_t len, DWORD timeout_ms) {
    if (!c->sh || c->broken || len > CHAN_MSG_MAX) return false;
    ChanRing *r = &c->sh->ring[c->side];
    uint64_t tail = r->tail;        /* ours: only we write it */
    uint64_t new_tail = 0;
    DWORD start = GetTickCount();
    for (int spins = 0;; spins += spins < 1000) {     /* (stops counting at 1000: no overflow) */
        uint64_t head = __atomic_load_n(&r->head, __ATOMIC_ACQUIRE);
        int put = chan_ring_put(c->data[c->side], c->ring_bytes, head, tail, type, (const uint8_t *)payload, len,
                                &new_tail);
        if (put < 0) { c->broken = true; return false; }
        if (put > 0) break;
        if (GetTickCount() - start > timeout_ms) return false;
        if (spins < 64) YieldProcessor();
        else Sleep(spins < 1000 ? 0 : 1);
    }
    __atomic_store_n(&r->tail, new_tail, __ATOMIC_RELEASE);
    /* Pairs with chan_arm: the store of tail before the load of waiting. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&r->waiting, __ATOMIC_RELAXED)) SetEvent(c->ev[1 - c->side]);
    return true;
}

int chan_recv(Chan *c, ChanMsg *m) {
    if (!c->sh || c->broken) return -1;
    int dir = 1 - c->side;
    ChanRing *r = &c->sh->ring[dir];
    uint64_t head = r->head;        /* ours */
    uint64_t tail = __atomic_load_n(&r->tail, __ATOMIC_ACQUIRE);   /* read once */
    uint64_t new_head = 0;
    int got = chan_ring_take(c->data[dir], c->ring_bytes, head, tail, m, &new_head);
    if (got < 0) { c->broken = true; return -1; }
    if (got > 0) __atomic_store_n(&r->head, new_head, __ATOMIC_RELEASE);
    return got;
}

bool chan_arm(Chan *c) {
    if (!c->sh) return false;
    ChanRing *r = &c->sh->ring[1 - c->side];
    __atomic_store_n(&r->waiting, 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&r->tail, __ATOMIC_ACQUIRE) != r->head) {
        __atomic_store_n(&r->waiting, 0u, __ATOMIC_RELAXED);
        return false;
    }
    return true;
}

void chan_disarm(Chan *c) {
    if (!c->sh) return;
    __atomic_store_n(&c->sh->ring[1 - c->side].waiting, 0u, __ATOMIC_RELAXED);
}

HANDLE chan_event(Chan *c) {
    return c->ev[c->side];
}

bool chan_wait(Chan *c, DWORD ms) {
    if (!chan_arm(c)) return true;
    DWORD w = WaitForSingleObject(c->ev[c->side], ms);
    chan_disarm(c);
    return w == WAIT_OBJECT_0;
}
