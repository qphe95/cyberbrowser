#ifndef TLS_LAZY_H
#define TLS_LAZY_H
#include <stdlib.h>

/* A big per-thread buffer, made on the heap the first time a thread uses it.
 * A static __thread array is part of every thread's TLS block instead, which
 * the loader allocates and zeroes whole for each thread: a tab runs ~40
 * threads, and its 2.8 MB block was ~115 MB of committed memory.
 * TLS_LAZY(T, name, n) declares T *name, n of them zeroed, this thread's.
 * (Never freed: the threads that use them are the engine's long-lived ones.) */
static inline void *tls_lazy_alloc(void **slot, size_t bytes)
{
    if (!*slot) {
        *slot = calloc(1, bytes);
        if (!*slot) abort();
    }
    return *slot;
}
#define TLS_LAZY(T, name, n) \
    static __thread T *name##_tls_; \
    T *name = (T *)tls_lazy_alloc((void **)&name##_tls_, sizeof(T) * (size_t)(n))

#endif
