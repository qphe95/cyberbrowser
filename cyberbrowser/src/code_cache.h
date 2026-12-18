#ifndef CODE_CACHE_H
#define CODE_CACHE_H

/* code_cache.h - the bytecode cache.  A page script's compiled form is kept,
 * keyed by its source's SHA-256, and the next load runs it instead of
 * parsing the script again.
 *
 * Bytecode is written only for a full compile (JS_EVAL_FLAG_NO_LAZY): a
 * lazily compiled function can't be written.  So a script missing from the
 * cache runs as always (lazily), is noted, and code_cache_flush compiles it
 * fully and saves it later, when the page is idle.
 *
 * The embedder keeps the entries: the tab in its site's folder through the
 * storage service (cache/code/<key>), the harness in a folder (CYBER_CODE_CACHE).
 * An entry is checked (its engine build, its source's whole SHA-256) before
 * its bytecode is read. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "quickjs.h"

typedef struct CodeCacheStore {
    /* The entry for key (32 hex digits) into *data (malloc'd); false if none. */
    bool (*load)(const char *key, uint8_t **data, size_t *len);
    void (*save)(const char *key, const uint8_t *data, size_t len);
} CodeCacheStore;

/* NULL: no cache (the default). */
void code_cache_set_store(const CodeCacheStore *store);

/* The cached compile of a classic script, or JS_UNDEFINED (then the script
 * is noted for code_cache_flush).  The caller runs it with JS_EvalFunction. */
GCValue code_cache_lookup(JSContextHandle ctx, const char *src, size_t len);
/* The same for a module script fetched from url (its name in the module
 * map, part of the key: the bytecode carries it): a JS_TAG_MODULE value,
 * compiled only, or JS_UNDEFINED (noted then). */
GCValue code_cache_lookup_module(JSContextHandle ctx, const char *src, size_t len, const char *url);

/* The engine's own scripts (compiled in, run in every new runtime): the
 * bytecode an earlier process saved, for this build and this source, or
 * JS_UNDEFINED.  Keyed by name, length and a fast hash of the source (no
 * SHA-256 of megabytes at every start).  *bc_out (malloc'd, may be NULL)
 * gets the entry's bytecode for the caller to keep. */
GCValue code_cache_lookup_builtin(JSContextHandle ctx, const char *src, size_t len, const char *name,
                                  uint8_t **bc_out, size_t *bc_len);
/* A built-in script's bytecode, compiled by the caller: saved by the next
 * code_cache_flush (not at once: the page is loading). */
void code_cache_note_builtin(const char *src, size_t len, const char *name, const uint8_t *bc, size_t bclen);

/* Compile and save up to max noted scripts; true if some are left. */
bool code_cache_flush(JSContextHandle ctx, int max);

/* A classic script's entry read ahead (any thread, code_cache.c): begin with its fetched source (hashed; -1 when not
 * read ahead), finish once the source is handed on (the store read). */
int code_cache_warm_begin(const char *src, size_t len);
void code_cache_warm_finish(int slot);
/* (the document's bytes so far, from its fetch thread: its inline scripts' entries read ahead; reset per document) */
void code_cache_inline_warm_feed(const char *buf, size_t n);
void code_cache_inline_warm_reset(void);

typedef struct CodeCacheStats {
    int hits, misses, saved, rejected;
    double read_ms, hash_ms;
} CodeCacheStats;
void code_cache_stats(CodeCacheStats *out);
/* A blob kept for this build under tag and data's SHA-256 (the wasm compiler's output for a module's bytes): into
 * *out (malloc'd); false if none, or no store. */
bool code_cache_blob_get(const char *tag, const void *data, size_t n, uint8_t **out, size_t *out_len);
void code_cache_blob_put(const char *tag, const void *data, size_t n, const void *val, size_t val_len);

/* A wasm module's instance factory (wasm/50_api.js), by the module's bytes: the compiled script, its source and
 * bytecode in one entry (one read; no factory text built, hashed or read back as JSON), or JS_UNDEFINED.  The
 * caller runs it with JS_EvalFunction. */
GCValue code_cache_lookup_wasm(JSContextHandle ctx, const void *bytes, size_t n);
/* The factory's source for those bytes, compiled and saved by code_cache_flush. */
void code_cache_note_wasm(const void *bytes, size_t n, const char *src, size_t len);

#endif
