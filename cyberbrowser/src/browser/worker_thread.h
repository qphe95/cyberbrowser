/* worker_thread.h - dedicated workers on threads of their own (worker_thread.c). */
#ifndef WORKER_THREAD_H
#define WORKER_THREAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <windows.h>
#include <quickjs.h>

enum {
    WTM_MESSAGE,        /* json + bufs: a message (either way) */
    WTM_ERROR_EVENT,    /* json { message, filename, lineno, colno }: an error the worker did not handle */
    WTM_FAILED,         /* the worker could not start */
    WTM_ENDED,          /* its thread has ended */
    WTM_HTTP,           /* (into the worker) a fetch's answer: row its id, json { status, url, err }, bufs [head, body] */
};

typedef struct WTMsg {
    struct WTMsg *next;
    int kind, row;
    char *json;
    int nbufs;
    uint8_t **bufs;
    size_t *lens;
} WTMsg;

typedef struct WThread WThread;

bool worker_thread_eligible(const char *src);
WThread *worker_thread_start(int row, const char *url, const char *src, const char *name);
/* A message made in ctx: json, and the ArrayBuffers of array bufs copied. */
WTMsg *worker_thread_msg(JSContextHandle ctx, int kind, const char *json, GCValue bufs);
GCValue worker_thread_msg_bufs(JSContextHandle ctx, const WTMsg *m);
void worker_thread_msg_free(WTMsg *m);
void worker_thread_post(WThread *t, WTMsg *m);       /* (takes m) */
void worker_thread_terminate(WThread *t);
void worker_thread_stop_all(void);
/* The page's side: what the workers sent, oldest first (a list); the event set when there is some. */
WTMsg *worker_thread_take_out(void);
HANDLE worker_thread_wake_event(void);
int worker_thread_running(void);

#endif
