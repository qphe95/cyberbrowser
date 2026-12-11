# Web workers on their own threads

Today a dedicated worker is a realm in the page's runtime, run on the page's
thread (browser/worker_api.c). Its work blocks the page: after scrolling
apple.com/iphone-duo, four three.js texture-decoder workers take ~0.5 s of the
page's thread, part of a 2.3 s stretch with no frames or timers. The HTML
standard gives each worker its own event loop, run in parallel with the page,
and every browser runs them on their own threads.

The obstacle is the heap. `GC_PAUSELESS_DESIGN.md` lists "several mutator
threads" as a non-goal: the heap has one JS thread. This design keeps that
rule *per domain* instead of per process.

## 1. GC domains

A **domain** is one JS thread's heap: its regions, allocation contexts,
collector state, registries, and its own collector thread. Every domain lives
inside the one heap reservation, so:

- a handle is still a granule index from `g_gc.heap_base`, valid in any thread;
  `gc_deref` stays pure arithmetic, nothing on the hot path changes;
- the liveness bitmap, cards and mark bitmaps are indexed by address and
  region-aligned, so domains never share a bitmap word;
- regions come from one shared pool (claiming is already atomic); each region
  records the domain that owns it, and a domain's collector only looks at its
  own regions;
- a value never points into another domain: a worker's realm shares nothing
  with the page's, and messages are cloned. A conservative stack word that
  happens to name another domain's object is ignored.

What is shared (`g_gc`, plus the pool fields moved out of `GCCore`): the
reservation, `alive`, `cards`, `handle_limit`, the region array and its
high-water mark, region commit/decommit, and the free-region pool.

What is per domain (`GCDomain`): `GCCore` less the pool (allocation contexts,
registries, recyclable list, config, stats, cycle flag), `GCCollector`,
`GCConc`, the collector's file statics (ref log, sweep and promotion
counters, hole scratch), and `GCState`'s engine registries (atoms, weak maps,
weak refs, finalization registries, viewed buffers) and its runtime.

The current domain is a thread-local pointer. The page's thread, its
collector thread and the engine's helper threads use the main domain; a
worker thread and its collector thread use the worker's. The names `g_core`,
`g_col` and `g_conc` become macros over that pointer, so the collector's code
is unchanged apart from region ownership tests.

The engine snapshot (`gc_snap_take`/`restore`) is the main domain's; workers
are ended before a document's snapshot is restored.

## 2. Engine state per thread

Each worker thread has its own `JSRuntime` (atoms, shapes, classes, job
queue). The engine's mutable file statics that are caches over one runtime's
objects (frame pools, inline caches, call caches, interrupt countdown, atom
caches, lazy-source lists, brand checks) become thread-local. Read-only
configuration (env switches) stays global. Background compile threads keep
serving the main runtime only; a worker runtime compiles on its own thread.

## 3. The worker thread

`new Worker(url)` starts a thread that makes a runtime and a worker global
scope with the APIs workers use: `postMessage`/`onmessage`/`close`,
`importScripts`, timers and microtasks, `console`, `performance`,
`TextEncoder`/`TextDecoder`, `atob`/`btoa`, `crypto.getRandomValues`, `URL`,
`Blob`, `fetch` and `XMLHttpRequest` (through the network process), and
`WebAssembly`. Messages cross as serialized bytes on a queue per direction;
`ArrayBuffer`s and typed arrays are copied as bytes (transferred ones too),
not through JSON. The page's side keeps the `Worker` object and delivers
`message`/`error` events as tasks of its event loop.

A worker that asks for something the thread doesn't provide gets what a
worker lacks in any browser: the name is undefined. `CYBER_WORKER_THREADS=0`
keeps the old in-page workers.

## 4. Order of work

1. Domains in the collector; a test role (`--type=jsmt`) running several
   runtimes on several threads with heavy allocation, compared with one.
2. Thread-local engine state, same test with closures, classes, regexps,
   promises, typed arrays, JSON, and the JIT tiers.
3. The worker thread and its global scope; local pages for each API.
4. apple.com/iphone-duo, YouTube, GitHub and Gemini, which use workers.
