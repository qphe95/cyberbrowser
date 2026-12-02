#ifndef CHAN_H
#define CHAN_H

/* libchan: a channel between two processes (SANDBOX_DESIGN.md section 4.2).
 *
 * One shared section holds a ring per direction; each message is an 8-byte
 * header (payload length, type) and its payload, padded to 8 bytes.  Head
 * and tail are byte counters that only grow.  A side that is about to sleep
 * sets its `waiting` flag and the other side signals its event only then, so
 * a busy channel moves messages with no system call.
 *
 * The peer is untrusted: it can rewrite the shared memory at any time.  Every
 * index and length is read once, checked, and a message is copied out before
 * it is returned; a corrupt ring marks the channel broken. */

#include <stdbool.h>
#include <stdint.h>
#include <windows.h>

#include "chan_ring.h"

typedef struct ChanShared ChanShared;

typedef struct Chan {
    HANDLE section;
    HANDLE ev[2];                   /* ev[s] wakes side s */
    int side;                       /* 0 or 1: side 0 sends on ring 0 */
    uint32_t ring_bytes;            /* a power of two */
    ChanShared *sh;
    uint8_t *data[2];               /* ring data, per direction */
    uint8_t *arena;                 /* the transfer arena (NULL: none) */
    uint32_t arena_bytes;
    uint8_t *pool;                  /* the frame pool (NULL: none), 64 KB aligned */
    uint32_t pool_bytes;
    bool broken;                    /* the peer corrupted the ring */
} Chan;

/* Create a channel and be its side 0.  ring_bytes: a power of two, at least
 * 2 * (CHAN_MSG_MAX + 8). */
bool chan_create(Chan *c, uint32_t ring_bytes);
/* (a transfer arena's size, at most) */
#define CHAN_ARENA_MAX (256u << 20)
/* As chan_create, with a transfer arena of arena_bytes after the rings (a
 * multiple of 64 KB): bulk data (an image's pixels) written by one side and
 * named by offset in a message, SANDBOX_DESIGN.md 4.2.  Its bytes are the
 * peer's to rewrite at any time: a reader takes them as data, never as
 * offsets or lengths. */
bool chan_create_arena(Chan *c, uint32_t ring_bytes, uint32_t arena_bytes);
/* (a frame pool's size, at most) */
#define CHAN_POOL_MAX (1024u << 20)
/* As chan_create_arena, and after the arena a frame pool of pool_bytes (a multiple of 64 KB, from a 64 KB
 * boundary of the section): reserved, not committed; a side commits a part of it when it first writes there
 * (chan_pool_commit), and it stays committed (a section's committed pages can't be given back).  Video frames
 * decoded into it are named by offset, as the arena's bytes, with no copy (SANDBOX_DESIGN.md 4.2). */
bool chan_create_pool(Chan *c, uint32_t ring_bytes, uint32_t arena_bytes, uint32_t pool_bytes);
/* The pool and its size (NULL, 0: none). */
uint8_t *chan_pool(Chan *c, uint32_t *bytes);
/* Commit bytes [off, off + n) of the pool, in this side's view (seen in every view). */
bool chan_pool_commit(Chan *c, uint32_t off, uint32_t n);
/* Whether bytes [off, off + n) of the pool are committed (a reader's check before it reads what the peer
 * names there: an uncommitted page would fault). */
bool chan_pool_committed(Chan *c, uint32_t off, uint32_t n);
/* The arena and its size (NULL, 0: none). */
uint8_t *chan_arena(Chan *c, uint32_t *bytes);
/* The consumer's mark in the arena (a counter its producer allocates by),
 * and setting it; a peer's value is only a hint to the producer. */
uint64_t chan_arena_done(Chan *c);
void chan_arena_set_done(Chan *c, uint64_t mark);
/* Use a channel created by another process (handles valid here). */
bool chan_attach(Chan *c, HANDLE section, HANDLE ev0, HANDLE ev1, int side);
void chan_close(Chan *c);

/* Send a message; waits (yielding) while the ring is full, up to timeout_ms.
 * False if it didn't fit in time, the payload is too large, or the channel
 * is broken. */
bool chan_send(Chan *c, uint16_t type, const void *payload, uint32_t len, DWORD timeout_ms);
/* Take the next message: 1 got one, 0 none waiting, -1 broken. */
int chan_recv(Chan *c, ChanMsg *m);

/* Before sleeping on chan_event(): announce it.  False if a message is
 * already waiting (don't sleep).  chan_disarm after waking. */
bool chan_arm(Chan *c);
void chan_disarm(Chan *c);
HANDLE chan_event(Chan *c);
/* Wait up to ms for a message (arm, wait, disarm).  True if one may be waiting. */
bool chan_wait(Chan *c, DWORD ms);

/* Make the channel's handles inheritable (for a child created with them). */
void chan_inheritable(Chan *c, bool on);

#endif
