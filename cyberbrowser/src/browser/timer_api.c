/* Auto-generated split from browser_api_impl.c */
#include "cyber_profile.h"
#include "cyber_env.h"
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <time.h>
#include <math.h>
#include <quickjs.h>
#include <quickjs_gc_unified.h>
#include "browser_api_impl.h"
#include "browser_api_impl_types.h"
#include "browser_api_impl_handle_helpers.h"
#include "browser_api_impl_internal.h"
#include "layout_api.h"
#include "html_dom.h"
#include "css_parser.h"
#include "gc_value_helpers.h"
#include "platform.h"
#include "js_quickjs.h"
#include "image_api.h"
#include <pthread.h>

/* Diagnostic: last property read on undefined/null before a TypeError. */
extern __thread char g_last_undefined_prop[256];

GCValue js_navigator_send_beacon(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (argc < 1) return JS_FALSE;
    
    const char *url = JS_ToCString(ctx, argv[0]);
    if (url) {
        // Capture the beacon URL
        capture_url_debug(url, "send_beacon");
    }
    
    // Always return true per spec (beacon is "fire and forget")
    return JS_TRUE;
}

// ============================================================================
// Timer API Implementation (setTimeout, setInterval, requestAnimationFrame, etc.)
// ============================================================================

#include <pthread.h>
/* (Long Animation Frames, below) */
double timer_loaf_now(void);
void timer_loaf_note(JSContextHandle ctx, GCValue fn, const char *invoker, const char *type, double start, double end);

// Maximum number of concurrent timers
#define MAX_TIMERS 8192   /* (a page with thousands pending: the harness, its tests, its frames all still get theirs) */
#define MAX_TIMER_ARGS 8

typedef enum {
    TIMER_TYPE_TIMEOUT,
    TIMER_TYPE_INTERVAL,
    TIMER_TYPE_RAF,           // requestAnimationFrame
    TIMER_TYPE_IDLE_CALLBACK  // requestIdleCallback
} TimerType;

typedef struct {
    int id;                           // Timer ID (positive integer)
    TimerType type;                   // Type of timer
    unsigned long long trigger_time;  // Time when timer should fire (ms)
    unsigned long long interval;      // For intervals: repeat interval (ms)
    int active;                       // 1 if active, 0 if cleared
    JSContextHandle realm;            // the realm that scheduled it (it runs there)
    
    // Callback storage - we store the function as a JS value
    // Since GCValue is a handle, we need to keep it alive
    int callback_handle;              // Index into callback storage
    
    // Arguments
    int arg_count;
    int arg_handles[MAX_TIMER_ARGS];  // Indices into callback storage for args
    int task_src;                     /* a task the browser queued (timer_queue_task), not the page's timer */
    unsigned long long delay_req;     /* the delay asked for (ms) */
} Timer;

/* (html_media_extract.c run_script: while the page's parser pumps after a script, the page's timers wait) */
int g_timer_parser_hold;
static int g_add_task_src;
/* (no longer than CYBER_PARSER_HOLD_MS past its time: a timer starved that long runs, as a scheduler's starvation
 * guard lets normal-priority tasks past loading ones; 0: held until the parser yields) */
static int g_parser_hold_ms = -1;
static inline bool timer_held(const Timer *t, unsigned long long now) {
    if (!g_timer_parser_hold || t->task_src || t->type == TIMER_TYPE_RAF) return false;
    /* Which: by default (t) timeouts and intervals with a delay.  Google Docs loads its modules from a 200 ms
     * timeout chain (~125 ms a step) that ran between its document's model chunks and held its load event till
     * ~2.4 s (Chrome fires it before that chain, ~0.4 s); YouTube's watch page instead needs its zero-delay
     * timeouts and idle callbacks while it parses: holding those too (a) put its title ~200 ms later.
     * CYBER_PARSER_HOLD_KIND: a = all the page's timers, d = delayed ones and idle callbacks, z = zero-delay
     * timeouts and idle callbacks, i = idle callbacks only, t = delayed timeouts only (the default) */
    static int kind_ = -1;
    if (kind_ < 0) { const char *e = getenv("CYBER_PARSER_HOLD_KIND"); kind_ = e && e[0] ? e[0] : 't'; }
    if (kind_ == 'i' && t->type != TIMER_TYPE_IDLE_CALLBACK) return false;
    if (kind_ == 't' && (t->type == TIMER_TYPE_IDLE_CALLBACK || t->delay_req == 0)) return false;
    if (kind_ == 'd' && t->type != TIMER_TYPE_IDLE_CALLBACK && t->delay_req == 0) return false;
    if (kind_ == 'z' && t->type != TIMER_TYPE_IDLE_CALLBACK && t->delay_req != 0) return false;
    if (g_parser_hold_ms < 0) { const char *e = getenv("CYBER_PARSER_HOLD_MS"); g_parser_hold_ms = e ? atoi(e) : 0; }
    return g_parser_hold_ms <= 0 || now < t->trigger_time + (unsigned long long)g_parser_hold_ms;
}

// Timer storage and management
typedef struct {
    Timer timers[MAX_TIMERS];
    int timer_count;
    int next_id;
    pthread_mutex_t mutex;
    
    // Callback storage - parallel array to keep JS objects alive
    // We use a simple scheme: store JS values that the GC knows about
    GCValue callbacks[MAX_TIMERS * (MAX_TIMER_ARGS + 1)];  // +1 for callback itself
    int callback_count;               // slots ever handed out (high-water mark)
    /* Slots released by fired or cleared timers and finished tasks, reused
     * before the high-water mark grows: a page that keeps scheduling (every
     * setTimeout takes a slot, and one per argument) would otherwise run out
     * after ~2300 and have every later timer silently dropped. */
    unsigned char callback_used[MAX_TIMERS * (MAX_TIMER_ARGS + 1)];
    int free_slots[MAX_TIMERS * (MAX_TIMER_ARGS + 1)];
    int free_count;
} TimerState;
// Static timer state - set up at runtime (timer_state_ensure_initialized, before any use): zero
// here, not in the executable (an initializer of its 1.5 MB of slots put them all in its file)
static TimerState g_timer_state;
static int g_timer_state_initialized = 0;
static int g_timer_hw;   /* (one past the highest slot ever used: the loops go no further) */

// Initialize timer state on first use
void timer_state_ensure_initialized(void) {
    if (!g_timer_state_initialized) {
        memset(&g_timer_state, 0, sizeof(g_timer_state));
        pthread_mutex_init(&g_timer_state.mutex, NULL);
        g_timer_state.next_id = 1;
        g_timer_state_initialized = 1;
    }
}

// Helper to check if a GCValue contains a reference type that needs root registration
static inline int gcvalue_is_reference(GCValue val) {
    // Negative tags are reference types (objects, strings, symbols, etc.)
    return GC_IS_REFERENCE(val);
}

// Store a JS value in the callback storage, returns handle index
int store_callback(JSContextHandle ctx, GCValue val) {
    (void)ctx;
    int idx;
    if (g_timer_state.free_count > 0) {
        idx = g_timer_state.free_slots[--g_timer_state.free_count];
    } else if (g_timer_state.callback_count < MAX_TIMERS * (MAX_TIMER_ARGS + 1)) {
        idx = g_timer_state.callback_count++;
    } else {
        static int warned;
        if (!warned++) fprintf(stderr, "[timers] callback storage full (%d in use): new timers are dropped\n",
                               g_timer_state.callback_count);
        return -1; // Full
    }
    // Store the handle directly
    g_timer_state.callbacks[idx] = val;
    g_timer_state.callback_used[idx] = 1;
    
    // Register as GC root if it's a reference type (callback functions need to survive GC)
    if (gcvalue_is_reference(val)) {
        GCHandle handle = GC_VALUE_GET_HANDLE(val);
        if (handle != GC_HANDLE_NULL) {
            gc_add_root(handle);
        }
    }
    return idx;
}

/* Drop a stored value: unroot it and make its slot reusable (once). */
static void release_callback(int idx) {
    if (idx < 0 || idx >= g_timer_state.callback_count || !g_timer_state.callback_used[idx]) return;
    GCValue val = g_timer_state.callbacks[idx];
    if (gcvalue_is_reference(val)) {
        GCHandle handle = GC_VALUE_GET_HANDLE(val);
        if (handle != GC_HANDLE_NULL) gc_remove_root(handle);
    }
    g_timer_state.callbacks[idx] = JS_UNDEFINED;
    g_timer_state.callback_used[idx] = 0;
    g_timer_state.free_slots[g_timer_state.free_count++] = idx;
}

// Get a stored callback by handle
GCValue get_callback(int handle) {
    if (handle < 0 || handle >= g_timer_state.callback_count) {
        return JS_UNDEFINED;
    }
    return g_timer_state.callbacks[handle];
}

// Helper to unregister all callback roots for a timer
void unregister_timer_roots(Timer *timer) {
    if (!timer) return;
    
    // Unroot and release the callback and its arguments
    release_callback(timer->callback_handle);
    for (int i = 0; i < timer->arg_count; i++) release_callback(timer->arg_handles[i]);
    timer->arg_count = 0;

    /* Free the slot: find_free_timer_slot requires active==0 && id==0.
     * Without this the slot leaked permanently after each one-shot timer,
     * exhausting the table after MAX_TIMERS timers and stalling YouTube's
     * RAF-driven scheduler (its deferred jobs then never ran). */
    timer->id = 0;
    timer->callback_handle = 0;
}

// Clear all timers and callback storage
static void rejections_drop(JSContextHandle realm);
void timer_api_reset(void) {
    /* (the promises waiting for their unhandledrejection: the old page's, gone with it) */
    rejections_drop(GC_HANDLE_NULL);
    timer_state_ensure_initialized();
    pthread_mutex_lock(&g_timer_state.mutex);
    
    // Unregister all GC roots before clearing
    for (int i = 0; i < g_timer_hw; i++) {
        if (g_timer_state.timers[i].id != 0) {
            unregister_timer_roots(&g_timer_state.timers[i]);
        }
    }
    
    // Clear all stored callbacks
    memset(&g_timer_state.callbacks, 0, sizeof(g_timer_state.callbacks));
    memset(&g_timer_state.callback_used, 0, sizeof(g_timer_state.callback_used));
    g_timer_state.callback_count = 0;
    g_timer_state.free_count = 0;
    
    // Reset timers
    memset(&g_timer_state.timers, 0, sizeof(g_timer_state.timers));
    g_timer_hw = 0;
    g_timer_state.timer_count = 0;
    g_timer_state.next_id = 1;
    
    pthread_mutex_unlock(&g_timer_state.mutex);
}

// Find a free timer slot
int find_free_timer_slot(void) {
    for (int i = 0; i < MAX_TIMERS; i++) {
        if (!g_timer_state.timers[i].active && g_timer_state.timers[i].id == 0) {
            return i;
            }
        }
    return -1;
}

// Add a new timer
int add_timer(JSContextHandle ctx, TimerType type, GCValue callback,
                     unsigned long long delay_ms, int arg_count, GCValue *args) {
    timer_state_ensure_initialized();
    pthread_mutex_lock(&g_timer_state.mutex);
    
    int slot = find_free_timer_slot();
    if (slot < 0) {
        pthread_mutex_unlock(&g_timer_state.mutex);
        if (CYBER_ENV(CYBER_T_RAF)) {
            fprintf(stderr, "[TIMER-FULL] type=%d count=%d\n", (int)type, g_timer_state.timer_count);
            fflush(stderr);
        }
        return 0; // No slots available
    }
    
    if (slot + 1 > g_timer_hw) g_timer_hw = slot + 1;
    Timer *timer = &g_timer_state.timers[slot];
    timer->id = g_timer_state.next_id++;
    timer->type = type;
    timer->trigger_time = page_time_ms() + delay_ms;
    timer->interval = (type == TIMER_TYPE_INTERVAL) ? delay_ms : 0;
    timer->active = 1;
    timer->realm = ctx;
    timer->task_src = g_add_task_src;
    timer->delay_req = delay_ms;
    
    // Store callback
    int cb_handle = store_callback(ctx, callback);
    if (cb_handle < 0) {
        timer->id = 0;
        timer->active = 0;
        pthread_mutex_unlock(&g_timer_state.mutex);
        return 0;
    }
    timer->callback_handle = cb_handle;
    
    // Store arguments (up to MAX_TIMER_ARGS)
    timer->arg_count = (arg_count > MAX_TIMER_ARGS) ? MAX_TIMER_ARGS : arg_count;
    for (int i = 0; i < timer->arg_count; i++) {
        int arg_handle = store_callback(ctx, args[i]);
        if (arg_handle < 0) {
            // Failed, clean up
            timer->arg_count = i;
            unregister_timer_roots(timer);
            timer->active = 0;
            pthread_mutex_unlock(&g_timer_state.mutex);
            return 0;
        }
        timer->arg_handles[i] = arg_handle;
    }
    
    g_timer_state.timer_count++;
    pthread_mutex_unlock(&g_timer_state.mutex);
    
    if (CYBER_ENV(CYBER_T_RAF)) {
        fprintf(stderr, "[TIMER-ADD] id=%d type=%d\n", timer->id, (int)type);
        fflush(stderr);
    }
    return timer->id;
}

// Clear a timer by ID
int clear_timer_by_id(int id) {
    if (id <= 0) return 0;
    
    timer_state_ensure_initialized();
    pthread_mutex_lock(&g_timer_state.mutex);
    for (int i = 0; i < g_timer_hw; i++) {
        if (g_timer_state.timers[i].id == id && g_timer_state.timers[i].active) {
            // Unregister GC roots for this timer's callback and args
            unregister_timer_roots(&g_timer_state.timers[i]);
            
            if (CYBER_ENV(CYBER_T_RAF) && g_timer_state.timers[i].type == TIMER_TYPE_RAF) {
                fprintf(stderr, "[RAF-CLEAR] id=%d\n", id);
                fflush(stderr);
            }
            g_timer_state.timers[i].active = 0;
            g_timer_state.timer_count--;
            pthread_mutex_unlock(&g_timer_state.mutex);
            return 1;
        }
    }
    pthread_mutex_unlock(&g_timer_state.mutex);
    return 0;
}

/* Clear every timer a realm scheduled (a frame's, when it goes away). */
void timer_cancel_realm(JSContextHandle realm) {
    rejections_drop(realm);
    timer_state_ensure_initialized();
    pthread_mutex_lock(&g_timer_state.mutex);
    for (int i = 0; i < g_timer_hw; i++) {
        Timer *t = &g_timer_state.timers[i];
        if (t->active && t->realm == realm) {
            unregister_timer_roots(t);
            t->active = 0;
            g_timer_state.timer_count--;
        }
    }
    pthread_mutex_unlock(&g_timer_state.mutex);
}

// Find the next timer that should fire, returns its ID or 0 if none
/* Not rendered (a hidden tab): animation frame callbacks wait, as in a
 * browser's background tab, until it is shown. */
/* The realms of pages in the back/forward cache: their timers wait. */
#define MAX_FROZEN 32
static JSContextHandle g_frozen[MAX_FROZEN];
static int g_frozen_n;
void timer_freeze_realm(JSContextHandle realm, bool frozen) {
    pthread_mutex_lock(&g_timer_state.mutex);
    for (int i = 0; i < g_frozen_n; i++)
        if (g_frozen[i] == realm) { g_frozen[i] = g_frozen[--g_frozen_n]; break; }
    if (frozen && g_frozen_n < MAX_FROZEN) g_frozen[g_frozen_n++] = realm;
    pthread_mutex_unlock(&g_timer_state.mutex);
}
static bool realm_frozen(JSContextHandle realm) {
    for (int i = 0; i < g_frozen_n; i++) if (g_frozen[i] == realm) return true;
    return false;
}
static bool g_raf_paused;

void timer_set_raf_paused(bool paused) { g_raf_paused = paused; }
bool timer_raf_paused(void) { return g_raf_paused; }

static inline bool timer_waits(const Timer *t) {
    return !t->active || (g_raf_paused && t->type == TIMER_TYPE_RAF) || (g_frozen_n && realm_frozen(t->realm));
}

int find_due_timer(unsigned long long current_time) {
    timer_state_ensure_initialized();
    pthread_mutex_lock(&g_timer_state.mutex);
    
    int due_id = 0;
    unsigned long long earliest_time = (unsigned long long)(-1);
    
    for (int i = 0; i < g_timer_hw; i++) {
        Timer *t = &g_timer_state.timers[i];
        /* (equal times: the one set first, by id; slots are reused, so their order is not the timers', HTML "run steps
         * after a timeout" waits for the earlier ones with the same timeout) */
        if (t->id > 0 && !timer_waits(t) && t->trigger_time <= current_time && !timer_held(t, current_time) &&
            (t->trigger_time < earliest_time || (t->trigger_time == earliest_time && t->id < due_id))) {
            earliest_time = t->trigger_time;
            due_id = t->id;
        }
    }
    
    pthread_mutex_unlock(&g_timer_state.mutex);
    return due_id;
}

/* (a timer, not an animation frame, that was due by t and has not run: media_source_api.c) */
bool timer_due_by(unsigned long long t) {
    timer_state_ensure_initialized();
    pthread_mutex_lock(&g_timer_state.mutex);
    bool due = false;
    for (int i = 0; i < g_timer_hw && !due; i++) {
        Timer *tm = &g_timer_state.timers[i];
        if (tm->id > 0 && tm->type != TIMER_TYPE_RAF && !timer_waits(tm) && tm->trigger_time <= t) due = true;
    }
    pthread_mutex_unlock(&g_timer_state.mutex);
    return due;
}

/* Return the trigger_time of the earliest pending timer, or (unsigned long long)-1
 * if none is pending.  The event loop uses this to wait for delayed timers
 * instead of dropping them when nothing is immediately due. */
unsigned long long timer_next_due_ms(void) {
    timer_state_ensure_initialized();
    pthread_mutex_lock(&g_timer_state.mutex);
    unsigned long long earliest = (unsigned long long)(-1);
    for (int i = 0; i < g_timer_hw; i++) {
        Timer *t = &g_timer_state.timers[i];
        if (t->id > 0 && !timer_waits(t) && t->trigger_time < earliest) {
            earliest = t->trigger_time;
        }
    }
    pthread_mutex_unlock(&g_timer_state.mutex);
    return earliest;
}

// Real IdleDeadline.timeRemaining() based on the deadline stored in the IdleDeadline object.
static GCValue js_idle_deadline_time_remaining(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    GCValue deadline_val = JS_GetPropertyStr(ctx, this_val, "__deadline");
    int64_t deadline = 0;
    if (JS_IsNumber(deadline_val)) {
        JS_ToInt64(ctx, &deadline, deadline_val);
    }
    int64_t now = (int64_t)page_time_ms();
    double remaining = (double)(deadline - now);
    if (remaining < 0) remaining = 0;
    return JS_NewFloat64(ctx, remaining);
}

// Current idle deadline used by requestIdleCallback.  The event loop sets this
// before draining timers so that IdleDeadline.timeRemaining() reflects the real
// remaining idle budget instead of a fixed value.
static unsigned long long g_idle_deadline_ms = 0;

void timer_set_idle_deadline(unsigned long long deadline_ms) {
    g_idle_deadline_ms = deadline_ms;
}

/* CYBER_TIMER_STATS=1: timer callbacks by where they are defined (calls,
 * wall time, timer type), the busiest printed at exit. */
#define TSTAT_MAX 4096
typedef struct { char key[200]; int type; uint64_t calls; double ms; } TimerStat;
static TimerStat *g_tstats;
static int g_tstat_n;

static int tstat_cmp(const void *a, const void *b) {
    double x = ((const TimerStat *)a)->ms, y = ((const TimerStat *)b)->ms;
    return x < y ? 1 : x > y ? -1 : 0;
}

static void tstat_dump(void) {
    static const char *types[] = { "timeout", "interval", "raf", "idle" };
    qsort(g_tstats, (size_t)g_tstat_n, sizeof(TimerStat), tstat_cmp);
    uint64_t calls = 0;
    double ms = 0;
    for (int i = 0; i < g_tstat_n; i++) { calls += g_tstats[i].calls; ms += g_tstats[i].ms; }
    fprintf(stderr, "[timers] %llu callbacks, %.1f ms, %d sites\n", (unsigned long long)calls, ms, g_tstat_n);
    for (int i = 0; i < g_tstat_n && i < 30; i++)
        fprintf(stderr, "[timers] %7.1f ms %6llu calls %-8s %s\n", g_tstats[i].ms,
                (unsigned long long)g_tstats[i].calls,
                g_tstats[i].type >= 0 && g_tstats[i].type < 4 ? types[g_tstats[i].type] : "?", g_tstats[i].key);
}

static TimerStat *tstat_for(JSContextHandle ctx, GCValue callback, int type) {
    static int on = -1;
    if (on < 0) {
        on = cyber_getenv("CYBER_TIMER_STATS") ? 1 : 0;
        if (on && (g_tstats = (TimerStat *)calloc(TSTAT_MAX, sizeof(TimerStat)))) atexit(tstat_dump);
        else on = 0;
    }
    if (!on) return NULL;
    char key[200];
    if (!JS_GetFunctionOrigin(ctx, callback, key, sizeof(key))) {
        GCValue nm = JS_GetPropertyStr(ctx, callback, "name");
        const char *s = JS_IsString(nm) ? JS_ToCString(ctx, nm) : NULL;
        snprintf(key, sizeof(key), "native %s", s && s[0] ? s : "?");
        if (s) JS_FreeCString(ctx, s);
    }
    for (int i = 0; i < g_tstat_n; i++)
        if (g_tstats[i].type == type && strcmp(g_tstats[i].key, key) == 0) return &g_tstats[i];
    if (g_tstat_n == TSTAT_MAX) return NULL;
    TimerStat *t = &g_tstats[g_tstat_n++];
    snprintf(t->key, sizeof(t->key), "%s", key);
    t->type = type;
    return t;
}

static double tstat_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

// Execute a timer callback by ID
void execute_timer(JSContextHandle ctx, int id) {
    CP_ACC("timer callback");
    pthread_mutex_lock(&g_timer_state.mutex);
    
    Timer *timer = NULL;
    int slot = -1;
    for (int i = 0; i < g_timer_hw; i++) {
        if (g_timer_state.timers[i].id == id && g_timer_state.timers[i].active) {
            timer = &g_timer_state.timers[i];
            slot = i;
            break;
        }
    }
    
    if (!timer) {
        pthread_mutex_unlock(&g_timer_state.mutex);
        return;
    }
    /* (it runs in its realm: `this` is that window) */
    if (SAFE_VALID(timer->realm)) ctx = timer->realm;
    
    // Get callback and args while holding lock
    GCValue callback = get_callback(timer->callback_handle);
    {
        /* (CYBER_LOAD_TRACE: what it is, for a long one's line) */
        extern double page_load_trace_clock(void);
        extern char g_timer_desc[200];
        g_timer_desc[0] = 0;
        if (page_load_trace_clock() > 0.0) {
            int ty_ = (int)timer->type;
            pthread_mutex_unlock(&g_timer_state.mutex);
            GCValue cb_ = callback;
            {   /* (a bound function: what it calls) */
                extern GCValue JS_GetBoundTarget(JSContextHandle ctx, GCValue val);
                for (int d_ = 0; d_ < 4; d_++) { GCValue t_ = JS_GetBoundTarget(ctx, cb_); if (!JS_IsFunction(ctx, t_)) break; cb_ = t_; }
            }
            GCValue s_ = JS_IsFunction(ctx, cb_) ? JS_ToString(ctx, cb_) : JS_UNDEFINED;
            const char *c_ = JS_IsString(s_) ? JS_ToCString(ctx, s_) : NULL;
            snprintf(g_timer_desc, sizeof g_timer_desc, "type %d delay %llu: %.150s", ty_, timer->delay_req, c_ ? c_ : "?");
            for (char *p_ = g_timer_desc; *p_; p_++) if (*p_ == '\n' || *p_ == '\r') *p_ = ' ';
            if (c_) JS_FreeCString(ctx, c_);
            if (JS_IsException(s_)) JS_GetException(ctx);
            pthread_mutex_lock(&g_timer_state.mutex);
        }
    }
    if (CYBER_ENV(CYBER_T_RAF) && timer->type == TIMER_TYPE_RAF) {
        fprintf(stderr, "[RAF-EXEC] id=%d cbIsFunc=%d\n", id, JS_IsFunction(ctx, callback));
        fflush(stderr);
    }
    GCValue args[MAX_TIMER_ARGS] = { [0 ... (MAX_TIMER_ARGS) - 1] = GC_UNDEFINED_INIT };
    int arg_count = timer->arg_count;
    for (int i = 0; i < arg_count; i++) {
        args[i] = get_callback(timer->arg_handles[i]);
    }
    
    /* (its type now: after the callback the slot may hold another timer, below) */
    const int run_type = (int)timer->type;
    // Handle different timer types
    if (timer->type == TIMER_TYPE_TIMEOUT || timer->type == TIMER_TYPE_RAF || timer->type == TIMER_TYPE_IDLE_CALLBACK) {
        // One-shot timer: mark as inactive before executing
        timer->active = 0;
        g_timer_state.timer_count--;
    } else if (timer->type == TIMER_TYPE_INTERVAL) {
        // Interval: schedule next trigger
        timer->trigger_time = page_time_ms() + timer->interval;
    }
    
    pthread_mutex_unlock(&g_timer_state.mutex);
    
    // Execute callback (outside lock to avoid deadlock)
    if (JS_IsFunction(ctx, callback)) {
        // For RAF, pass the timestamp as argument
        if (timer->type == TIMER_TYPE_RAF && arg_count == 0) {
            /* (the time origin's timeline, as performance.now(): one frame's callbacks share it) */
            extern double g_performance_time_origin;
            extern double performance_get_time_ms(void);
            double ts = performance_get_time_ms() + (double)JS_time_offset_ms - g_performance_time_origin;
            extern double timer_frame_now(void);
            ts = timer_frame_now();
            args[0] = JS_NewFloat64(ctx, floor(ts * 200.0) / 200.0);
            arg_count = 1;
        }
        
        // For idle callback, pass an IdleDeadline object with a real deadline.
        if (timer->type == TIMER_TYPE_IDLE_CALLBACK && arg_count == 0) {
            unsigned long long idle_deadline_ms = g_idle_deadline_ms ? g_idle_deadline_ms : (page_time_ms() + 16);
            GCValue idle_deadline = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, idle_deadline, "didTimeout", JS_FALSE);
            JS_SetPropertyStr(ctx, idle_deadline, "__deadline",
                JS_NewInt64(ctx, (int64_t)idle_deadline_ms));
            JS_SetPropertyStr(ctx, idle_deadline, "timeRemaining",
                JS_NewCFunction(ctx, js_idle_deadline_time_remaining, "timeRemaining", 0));
            args[0] = idle_deadline;
            arg_count = 1;
        }
        
        GCValue global_obj = JS_GetGlobalObject(ctx);
        TimerStat *ts = tstat_for(ctx, callback, (int)timer->type);
        double ts0 = ts ? tstat_now_ms() : 0;
        int ttype_ = (int)timer->type;
        double lf0_ = timer_loaf_now();
        GCValue result = JS_Call(ctx, callback, global_obj, arg_count, args);
        if (ts) { ts->calls++; ts->ms += tstat_now_ms() - ts0; }
        {
            double lf1_ = timer_loaf_now();
            if (lf1_ - lf0_ >= 5.0)
                timer_loaf_note(ctx, callback, ttype_ == TIMER_TYPE_TIMEOUT ? "TimerHandler:setTimeout" : ttype_ == TIMER_TYPE_INTERVAL ? "TimerHandler:setInterval" :
                                ttype_ == TIMER_TYPE_RAF ? "FrameRequestCallback" : "IdleRequestCallback", "user-callback", lf0_, lf1_);
        }
        if (JS_IsException(result)) {
            GCValue exc = JS_GetException(ctx);
            /* (HTML "report an exception": the window's error event) */
            {
                GCValue report = JS_GetPropertyStr(ctx, global_obj, "reportError");
                if (JS_IsFunction(ctx, report)) {
                    GCValue r = JS_Call(ctx, report, global_obj, 1, &exc);
                    if (JS_IsException(r)) JS_GetException(ctx);
                }
            }
            const char *exc_str = JS_ToCString(ctx, exc);
            GCValue stack_val = JS_GetPropertyStr(ctx, exc, "stack");
            const char *stack = NULL;
            if (!JS_IsUndefined(stack_val) && !JS_IsNull(stack_val)) {
                stack = JS_ToCString(ctx, stack_val);
            }
            {
                if (exc_str) {
                    platform_log(LOG_LEVEL_WARN, "timer", "Timer callback exception: %s", exc_str);
                }
                if (stack) {
                    platform_log(LOG_LEVEL_WARN, "timer", "Timer callback stack: %s", stack);
                }
                // Diagnostic: when the error is "not a function", print the
                // callback identity so we can identify which API is missing.
                if (exc_str && strstr(exc_str, "not a function")) {
                    GCValue cb_name = JS_GetPropertyStr(ctx, callback, "name");
                    GCValue cb_len = JS_GetPropertyStr(ctx, callback, "length");
                    GCValue cb_ctor = JS_GetPropertyStr(ctx, callback, "constructor");
                    GCValue ctor_name = JS_IsObject(cb_ctor) ? JS_GetPropertyStr(ctx, cb_ctor, "name") : JS_UNDEFINED;
                    int32_t cb_len_i = 0; JS_ToInt32(ctx, &cb_len_i, cb_len);
                    const char *name = JS_ToCString(ctx, cb_name);
                    const char *ctor_name_c = JS_IsString(ctor_name) ? JS_ToCString(ctx, ctor_name) : NULL;
                    platform_log(LOG_LEVEL_WARN, "timer", "Timer callback name=%s length=%d ctor=%s", name ? name : "?", cb_len_i, ctor_name_c ? ctor_name_c : "?");
                    platform_log(LOG_LEVEL_WARN, "timer", "Timer callback last_undefined_prop='%s'", g_last_undefined_prop ? g_last_undefined_prop : "");
                    if (name) JS_FreeCString(ctx, name);
                    if (ctor_name_c) JS_FreeCString(ctx, ctor_name_c);
                    GCValue toString_fn = JS_GetPropertyStr(ctx, callback, "toString");
                    if (JS_IsFunction(ctx, toString_fn)) {
                        GCValue cb_str_val = JS_Call(ctx, toString_fn, callback, 0, NULL);
                        const char *cb_str = JS_ToCString(ctx, cb_str_val);
                        if (cb_str) {
                            platform_log(LOG_LEVEL_WARN, "timer", "Timer callback toString (first 2000 chars): %.2000s", cb_str);
                        }
                    }
                }
            }
        }
        (void)result; // Result is ignored for timer callbacks
        /* Microtask checkpoint after each task (HTML event loop): promise
         * reactions queued by this callback run before the next timer. */
        timer_microtask_checkpoint(ctx);
    }
    // For one-shot timers, unregister roots after execution (they won't be accessed again)
    // For intervals, keep roots registered as they'll be called again
    /* (by the type it ran as, and only while the slot is still its own: an interval that cleared itself
     * and set a timeout in its callback gave its slot to the new timer, whose type the slot then read; the
     * new timeout lost its id here and stayed active with id 0, the earliest due, and find_due_timer's 0
     * ran no timer again: Gemini froze, its event loop spinning ~300,000 turns a second) */
    if (run_type == TIMER_TYPE_TIMEOUT || run_type == TIMER_TYPE_RAF || run_type == TIMER_TYPE_IDLE_CALLBACK) {
        // We need to re-acquire lock to safely access timer state
        pthread_mutex_lock(&g_timer_state.mutex);
        if (timer->id == id && !timer->active) unregister_timer_roots(timer);
        pthread_mutex_unlock(&g_timer_state.mutex);
    }
}

// Process all due timers - called from interrupt handler
// Returns 1 if any timers were processed
/* Promises rejected with no handler (HTML 8.1.7.3, "about-to-be-notified
 * rejected promises"), by the realm that rejected them: after a microtask
 * checkpoint, those still unhandled fire unhandledrejection at their
 * realm's window, and are reported unless that is canceled. */
#define MAX_REJECTIONS 256
static struct { GCValue promise; JSContextHandle realm; int armed; } g_rejections[MAX_REJECTIONS];   /* (armed: the checkpoint's batch that saw it, 0 none yet) */
static int g_arm_batch;
/* (the batches whose notify tasks are queued, oldest first: each task takes the oldest) */
static int g_batch_q[256], g_batch_qh, g_batch_qn;
static int g_rejection_count;

static void promise_rejection_tracker(JSContextHandle ctx, GCValue promise, GCValue reason,
                                      JS_BOOL is_handled, void *opaque) {
    (void)reason; (void)opaque;
    if (!is_handled) {
        if (g_rejection_count >= MAX_REJECTIONS || !JS_IsObject(promise)) return;
        gc_add_root(GC_VALUE_GET_HANDLE(promise));
        g_rejections[g_rejection_count].promise = promise;
        g_rejections[g_rejection_count].realm = ctx;
        g_rejections[g_rejection_count].armed = 0;
        g_rejection_count++;
        return;
    }
    for (int i = 0; i < g_rejection_count; i++) {
        if (GC_VALUE_GET_HANDLE(g_rejections[i].promise) != GC_VALUE_GET_HANDLE(promise)) continue;
        gc_remove_root(GC_VALUE_GET_HANDLE(promise));
        memmove(&g_rejections[i], &g_rejections[i + 1], (size_t)(g_rejection_count - i - 1) * sizeof g_rejections[0]); g_rejection_count--;
        return;
    }
}

/* (a realm's waiting rejections dropped (all of them: null): their realm is going, and its handles with it) */
static void rejections_drop(JSContextHandle realm) {
    for (int k = 0; k < g_rejection_count; ) {
        if (realm != GC_HANDLE_NULL && g_rejections[k].realm != realm) { k++; continue; }
        gc_remove_root(GC_VALUE_GET_HANDLE(g_rejections[k].promise));
        memmove(&g_rejections[k], &g_rejections[k + 1], (size_t)(g_rejection_count - k - 1) * sizeof g_rejections[0]); g_rejection_count--;
    }
}

void timer_install_rejection_tracker(JSRuntimeHandle rt) {
    JS_SetHostPromiseRejectionTracker(rt, promise_rejection_tracker, NULL);
}

/* (the ones a checkpoint saw: their event's task now; a handler attached since took them off the list) */
static void notify_rejections(int upto) {
    for (int k = 0; k < g_rejection_count; ) {
        if (!g_rejections[k].armed || g_rejections[k].armed > upto) { k++; continue; }   /* (one a later checkpoint saw: its own task) */
        GCValue promise = g_rejections[k].promise;
        JSContextHandle realm = g_rejections[k].realm;
        memmove(&g_rejections[k], &g_rejections[k + 1], (size_t)(g_rejection_count - k - 1) * sizeof g_rejections[0]); g_rejection_count--;   /* (the rest in rejection order) */
        GCValue reason = JS_PromiseResult(realm, promise);
        GCValue global = JS_GetGlobalObject(realm);
        GCValue ctor = JS_GetPropertyStr(realm, global, "PromiseRejectionEvent");
        bool canceled = false;
        if (JS_IsFunction(realm, ctor)) {
            GCValue init = JS_NewObject(realm);
            JS_SetPropertyStr(realm, init, "cancelable", JS_TRUE);
            JS_SetPropertyStr(realm, init, "promise", promise);
            JS_SetPropertyStr(realm, init, "reason", reason);
            GCValue args[2] = { JS_NewString(realm, "unhandledrejection"), init };
            GCValue ev = JS_CallConstructor(realm, ctor, 2, args);
            if (JS_IsObject(ev)) {
                GCValue r = js_event_target_dispatchEvent(realm, global, 1, &ev);
                canceled = JS_IsBool(r) && !JS_ToBool(realm, r);
            } else {
                JS_GetException(realm);
            }
        }
        if (!canceled) {
            const char *m = JS_ToCString(realm, reason);
            GCValue st = JS_IsObject(reason) ? JS_GetPropertyStr(realm, reason, "stack") : JS_UNDEFINED;
            const char *s = JS_IsString(st) ? JS_ToCString(realm, st) : NULL;
            platform_log(LOG_LEVEL_WARN, "console", "Uncaught (in promise) %s%s%s", m ? m : "?",
                         s ? "\n" : "", s ? s : "");
            if (!m) JS_GetException(realm);
        }
        gc_remove_root(GC_VALUE_GET_HANDLE(promise));
    }
}

unsigned long long g_anim_task_ms;

static GCValue js_notify_rejections_task(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    (void)argc; (void)argv;
    int upto = 0x7fffffff;
    if (g_batch_qn > 0) { upto = g_batch_q[g_batch_qh]; g_batch_qh = (g_batch_qh + 1) & 255; g_batch_qn--; }
    notify_rejections(upto);
    (void)ctx;
    return JS_UNDEFINED;
}

/* (Long Tasks: a task's start, the last event-loop wait's end or the last task's checkpoint; a task of 50 ms or more
 * to its window's __cyberLongTask, platform_api.js) */
static double g_task_mark_ms = -1.0;
static bool g_in_long_report;
static double task_now_ms(void) {
    extern double g_performance_time_origin;
    extern double performance_get_time_ms(void);
    return performance_get_time_ms() + (double)JS_time_offset_ms - g_performance_time_origin;
}
double timer_loaf_now(void) { return task_now_ms(); }
/* (Long Animation Frames' script timing: the callbacks of the task that ran 5 ms or more, each its invoker, its kind,
 * its times and its function's source location; given to __cyberLongTask with the task, PerformanceScriptTiming) */
typedef struct { char invoker[200]; char type[24]; double start, end; char url[1024]; char fn[160]; int line, col, pos; } LoafScript;
static LoafScript g_loaf[8];
static int g_loaf_n;
extern GCValue JS_UnwrapBoundFunction(JSContextHandle ctx, GCValue v);
void timer_loaf_note(JSContextHandle ctx, GCValue fn, const char *invoker, const char *type, double start, double end) {
    if (g_loaf_n >= 8 || !SAFE_VALID(ctx)) return;
    LoafScript *l = &g_loaf[g_loaf_n++];
    snprintf(l->invoker, sizeof l->invoker, "%s", invoker ? invoker : "");
    snprintf(l->type, sizeof l->type, "%s", type ? type : "");
    l->start = start; l->end = end;
    l->url[0] = 0; l->fn[0] = 0; l->line = -1; l->col = -1; l->pos = -2;
    /* (a script block: its URL its source, from its start) */
    if (!JS_IsFunction(ctx, fn) && strcmp(l->type, "user-callback")) { snprintf(l->url, sizeof l->url, "%s", l->invoker); l->line = 1; l->col = 1; l->pos = 0; return; }
    GCValue t = JS_IsFunction(ctx, fn) ? JS_UnwrapBoundFunction(ctx, fn) : JS_UNDEFINED;
    if (!JS_IsFunction(ctx, t)) return;
    GCValue v = JS_GetPropertyStr(ctx, t, "fileName");
    if (JS_IsException(v)) { JS_GetException(ctx); v = JS_UNDEFINED; }
    const char *s = JS_IsString(v) ? JS_ToCString(ctx, v) : NULL;
    if (s) { snprintf(l->url, sizeof l->url, "%s", s); JS_FreeCString(ctx, s); }
    v = JS_GetPropertyStr(ctx, t, "name");
    if (JS_IsException(v)) { JS_GetException(ctx); v = JS_UNDEFINED; }
    s = JS_IsString(v) ? JS_ToCString(ctx, v) : NULL;
    if (s) { snprintf(l->fn, sizeof l->fn, "%s", s); JS_FreeCString(ctx, s); }
    int32_t n = 0;
    v = JS_GetPropertyStr(ctx, t, "lineNumber");
    if (JS_IsException(v)) JS_GetException(ctx); else if (JS_IsNumber(v) && !JS_ToInt32(ctx, &n, v)) l->line = n;
    v = JS_GetPropertyStr(ctx, t, "columnNumber");
    if (JS_IsException(v)) JS_GetException(ctx); else if (JS_IsNumber(v) && !JS_ToInt32(ctx, &n, v)) l->col = n;
}
void timer_task_mark(void) { g_task_mark_ms = task_now_ms(); }
static void task_end(JSContextHandle ctx) {
    if (g_in_long_report || !SAFE_VALID(ctx)) return;
    double now = task_now_ms();
    if (g_task_mark_ms >= 0.0 && now - g_task_mark_ms >= 50.0) {
        GCValue g = JS_GetGlobalObject(ctx);
        GCValue f = JS_GetPropertyStr(ctx, g, "__cyberLongTask");
        if (JS_IsFunction(ctx, f)) {
            g_in_long_report = true;
            GCValue list = JS_NewArray(ctx);
            for (int i = 0; i < g_loaf_n; i++) {
                LoafScript *l = &g_loaf[i];
                if (l->end < g_task_mark_ms - 1.0) continue;
                GCValue o = JS_NewObject(ctx);
                JS_SetPropertyStr(ctx, o, "invoker", JS_NewString(ctx, l->invoker));
                JS_SetPropertyStr(ctx, o, "invokerType", JS_NewString(ctx, l->type));
                JS_SetPropertyStr(ctx, o, "start", JS_NewFloat64(ctx, l->start));
                JS_SetPropertyStr(ctx, o, "end", JS_NewFloat64(ctx, l->end));
                JS_SetPropertyStr(ctx, o, "sourceURL", JS_NewString(ctx, l->url));
                JS_SetPropertyStr(ctx, o, "sourceFunctionName", JS_NewString(ctx, l->fn));
                JS_SetPropertyStr(ctx, o, "sourceLine", JS_NewInt32(ctx, l->line));
                JS_SetPropertyStr(ctx, o, "sourceColumn", JS_NewInt32(ctx, l->col));
                if (l->pos > -2) JS_SetPropertyStr(ctx, o, "sourceCharPosition", JS_NewInt32(ctx, l->pos));
                JS_SetPropertyUint32(ctx, list, (uint32_t)i, o);
            }
            GCValue a[3] = { JS_NewFloat64(ctx, g_task_mark_ms), JS_NewFloat64(ctx, now), list };
            GCValue r = JS_Call(ctx, f, JS_UNDEFINED, 3, a);
            if (JS_IsException(r)) JS_GetException(ctx);
            g_in_long_report = false;
        }
    }
    g_loaf_n = 0;
    g_task_mark_ms = task_now_ms();
}
void timer_microtask_checkpoint(JSContextHandle ctx) {
    CP_ACC("microtask checkpoint");
    g_anim_task_ms = 0;
    JSRuntimeHandle rt = JS_GetRuntime(ctx);
    JSContextHandle pctx = GC_HANDLE_NULL;
    /* (debug, CYBER_MT_LOG=<ms>: a checkpoint longer than that printed with its job count) */
    static double mt_log = -1.0;
    if (mt_log < 0.0) { const char *e_ = cyber_getenv("CYBER_MT_LOG"); mt_log = e_ ? atof(e_) : 0.0; }
    double mt0_ = mt_log > 0.0 ? platform_get_time_ms() : 0.0;
    int mt_n_ = 0;
    for (int guard = 0; guard < 100000 && JS_ExecutePendingJob(rt, &pctx) > 0; guard++) { mt_n_++; }
    if (mt_log > 0.0 && platform_get_time_ms() - mt0_ >= mt_log)
        fprintf(stderr, "[mt] checkpoint %.1f ms, %d jobs\n", platform_get_time_ms() - mt0_, mt_n_);
    task_end(ctx);
    if (g_rejection_count) {
        /* (HTML "notify about rejected promises": the ones this checkpoint finds, their events in a task queued now,
         * behind the tasks already queued; a handler attached before it runs means no event) */
        bool fresh = false;
        int batch = ++g_arm_batch;
        for (int k = 0; k < g_rejection_count; k++) if (!g_rejections[k].armed) { g_rejections[k].armed = batch; fresh = true; }
        if (fresh) {
            /* (a window's: a task of its own; a worker's timers turn elsewhere: there, now) */
            GCValue doc_ = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "document");
            GCValue st = JS_IsObject(doc_) ? JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "setTimeout") : JS_UNDEFINED;
            bool queued = false;
            if (JS_IsFunction(ctx, st)) {
                GCValue args[2] = { JS_NewCFunction(ctx, js_notify_rejections_task, "notifyRejections", 0), JS_NewInt32(ctx, 0) };
                GCValue r = JS_Call(ctx, st, JS_UNDEFINED, 2, args);
                if (JS_IsException(r)) JS_GetException(ctx);
                else {
                    queued = true;
                    if (g_batch_qn < 256) { g_batch_q[(g_batch_qh + g_batch_qn) & 255] = batch; g_batch_qn++; }
                }
            }
            if (!queued) {
                notify_rejections(0x7fffffff);
                for (int guard = 0; guard < 100000 && JS_ExecutePendingJob(rt, &pctx) > 0; guard++) {}
            }
        }
    }
}

/* (real time a drain of the event loop runs tasks to: 0 none; page_engine.c) */
unsigned long long g_task_deadline_ms;
char g_timer_desc[200];   /* (the running timer, CYBER_LOAD_TRACE) */

/* (CYBER_LOAD_TRACE: the tasks longer than this traced; CYBER_LOAD_TRACE_TASK_MS, 20 ms by default) */
static double load_trace_task_ms(void) {
    static double v = -1.0;
    if (v < 0.0) { const char *e = cyber_getenv("CYBER_LOAD_TRACE_TASK_MS"); v = e && *e ? atof(e) : 20.0; }
    return v;
}

int timer_process_due(JSContextHandle ctx) {
    g_anim_task_ms = 0;
    fflush(stderr);   /* logs reach the file at least once a turn (see main) */
    /* Microtasks queued before this turn (by the scripts that just ran)
     * come before any timer. */
    extern double page_load_trace_clock(void);
    double pd0 = page_load_trace_clock();
    timer_microtask_checkpoint(ctx);
    double pd1 = page_load_trace_clock();
    unsigned long long now = page_time_ms();
    /* Finished network requests settle their fetch() promises first, and
     * inserted stylesheets that arrived fire load. */
    int processed = js_quickjs_net_poll(ctx);
    double pd2 = page_load_trace_clock();
    processed += dom_poll_stylesheet_loads(ctx);
    double pd25 = page_load_trace_clock();
    /* Media tasks (MSE update events, playback events) too. */
    processed += media_tick(ctx);
    double pd3 = page_load_trace_clock();
    if (processed) timer_microtask_checkpoint(ctx);
    double pd4 = page_load_trace_clock();
    if (pd0 > 0.0 && pd4 - pd0 > 20.0)
        fprintf(stderr, "[load-trace] %.1f turn start: microtasks %.1f, network %.1f, sheets %.1f, media %.1f, microtasks after %.1f ms\n",
                pd0, pd1 - pd0, pd2 - pd1, pd25 - pd2, pd3 - pd25, pd4 - pd3);
    /* Frame navigations (browser/frame_api.c): a frame's page loads. */
    if (frame_api_process()) { processed++; timer_microtask_checkpoint(ctx); }
    
    /* (a frame: its animations updated, and their events sent, before its animation frame callbacks, HTML 8.1.7.3
     * "update animations and send events" then "run the animation frame callbacks") */
    {
        bool raf_due = false;
        pthread_mutex_lock(&g_timer_state.mutex);
        for (int i = 0; i < g_timer_hw && !raf_due; i++)
            if (g_timer_state.timers[i].type == TIMER_TYPE_RAF && !timer_waits(&g_timer_state.timers[i]) && g_timer_state.timers[i].trigger_time <= now)
                raf_due = true;
        pthread_mutex_unlock(&g_timer_state.mutex);
        if (raf_due) {
            /* (the frame's time: its animations' timeline's and its callbacks', HTML "update the rendering") */
            extern double g_performance_time_origin;
            extern double performance_get_time_ms(void);
            extern double g_frame_ts;
            g_frame_ts = performance_get_time_ms() + (double)JS_time_offset_ms - g_performance_time_origin;
            extern void anim_api_update_before_raf(JSContextHandle ctx);
            anim_api_update_before_raf(ctx);
            timer_microtask_checkpoint(ctx);
        }
    }
    // Process up to 10 timers per call to avoid blocking too long
    for (int i = 0; i < 10; i++) {
        /* (each a task: past the drain's time, the rest wait for a later turn,
         * what the event loop has besides (load, a frame) going between them) */
        if (i > 0 && g_task_deadline_ms && platform_get_time_ms() >= g_task_deadline_ms) break;
        int due_id = find_due_timer(now);
        if (due_id == 0) break;
        
        double te0 = page_load_trace_clock();
        execute_timer(ctx, due_id);
        processed++;
        /* each timer is a task: the microtasks it queued run before the next */
        timer_microtask_checkpoint(ctx);
        if (te0 > 0.0 && page_load_trace_clock() - te0 > load_trace_task_ms()) fprintf(stderr, "[load-trace] %.1f timer %d: %.1f ms, %s\n", te0, due_id, page_load_trace_clock() - te0, g_timer_desc);
    }

    /* A rendering opportunity: scrolls fire their events, transitions and
     * animations theirs, intersection observers see layout changes. */
    extern double page_load_trace_clock(void);
    double tk[9];
    tk[0] = page_load_trace_clock();
    processed += layout_scroll_tick(ctx);
    tk[1] = page_load_trace_clock();
    processed += anim_api_tick(ctx);
    tk[2] = page_load_trace_clock();
    processed += image_api_tick(ctx);
    tk[3] = page_load_trace_clock();
    processed += worker_api_tick(ctx);
    tk[4] = page_load_trace_clock();
    processed += intersection_observers_tick(ctx);
    tk[5] = page_load_trace_clock();
    processed += resize_observers_tick(ctx);
    tk[6] = page_load_trace_clock();
    processed += frame_api_resize_tick();
    tk[7] = page_load_trace_clock();
    processed += layout_render_tick(ctx);
    tk[8] = page_load_trace_clock();
    /* (CYBER_LOAD_TRACE: a rendering opportunity's steps that took long) */
    if (tk[0] > 0.0 && tk[8] - tk[0] > load_trace_task_ms())
        fprintf(stderr, "[load-trace] %.1f ticks: scroll %.1f, anim %.1f, image %.1f, worker %.1f, intersection %.1f, resize %.1f, frames %.1f, render %.1f ms\n",
                tk[0], tk[1] - tk[0], tk[2] - tk[1], tk[3] - tk[2], tk[4] - tk[3], tk[5] - tk[4], tk[6] - tk[5], tk[7] - tk[6], tk[8] - tk[7]);
    return processed;
}

// Check if any timer is pending (for interrupt handler)
int timer_has_pending(void) {
    if (frame_api_pending()) return 1;
    pthread_mutex_lock(&g_timer_state.mutex);
    
    unsigned long long now = page_time_ms();
    int has_pending = 0;
    
    for (int i = 0; i < g_timer_hw; i++) {
        if (!timer_waits(&g_timer_state.timers[i]) && g_timer_state.timers[i].trigger_time <= now) {
            has_pending = 1;
            break;
        }
    }
    
    pthread_mutex_unlock(&g_timer_state.mutex);
    return has_pending;
}

// ============================================================================
// JavaScript API Bindings
// ============================================================================

// setTimeout(callback, delay, ...args)
/* setTimeout / setInterval with a string: a function that runs it, by indirect eval (a classic script's global scope) */
/* (Trusted Types first, trusted_types.js __cyberTTTimer: a TrustedScript's text, or a string the default policy passes, for
 * the sink "Window setTimeout" and the like; then run without a second check) */
static GCValue timer_string_callback(JSContextHandle ctx, GCValue v, bool interval) {
    static const char mk[] = "(function (c) { return function () { var t = globalThis.__cyberTrustedEval || globalThis.__cyberTTTimerRun; if (t) t(c); else (0, eval)(c); }; })";
    GCValue code = GC_UNDEFINED;
    GCValue tf = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyberTTTimer");
    if (JS_IsFunction(ctx, tf)) {
        GCValue a[2] = { v, JS_NewBool(ctx, interval) };
        code = JS_Call(ctx, tf, JS_UNDEFINED, 2, a);
        if (JS_IsException(code)) return JS_EXCEPTION;
    } else code = JS_ToString(ctx, v);
    if (JS_IsException(code)) { JS_GetException(ctx); return JS_UNDEFINED; }
    /* (Content Security Policy: checked now, HTML timer initialization steps: a blocked string is no timer (0), its
     * violation reported, no exception; one allowed now runs whatever policy comes later) */
    {
        GCValue ce = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyberCspEval");
        if (JS_IsFunction(ctx, ce)) {
            GCValue a2[2] = { code, JS_TRUE };
            GCValue ok = JS_Call(ctx, ce, JS_UNDEFINED, 2, a2);
            if (JS_IsException(ok)) { JS_GetException(ctx); return JS_UNDEFINED; }
        }
    }
    GCValue f = JS_Eval(ctx, mk, sizeof mk - 1, "<timer-string>", JS_EVAL_TYPE_GLOBAL);
    if (!JS_IsFunction(ctx, f)) { JS_GetException(ctx); return JS_UNDEFINED; }
    GCValue r = JS_Call(ctx, f, JS_UNDEFINED, 1, &code);
    if (JS_IsException(r)) { JS_GetException(ctx); return JS_UNDEFINED; }
    return r;
}

/* (a TrustedScript: code, as a string is) */
static bool timer_code_like(JSContextHandle ctx, GCValue v) {
    GCValue tt = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyberTrustedTypes");
    GCValue f = JS_IsObject(tt) ? JS_GetPropertyStr(ctx, tt, "typeOf") : JS_UNDEFINED;
    if (!JS_IsFunction(ctx, f)) return false;
    GCValue r = JS_Call(ctx, f, tt, 1, &v);
    if (JS_IsException(r)) { JS_GetException(ctx); return false; }
    bool yes = false;
    if (JS_IsString(r)) { const char *s = JS_ToCString(ctx, r); yes = s && !strcmp(s, "TrustedScript"); if (s) JS_FreeCString(ctx, s); }
    return yes;
}
GCValue js_set_timeout(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    
    if (argc < 1) {
        return JS_NewInt32(ctx, 0);
    }
    
    // Check if first argument is undefined or null
    if (JS_IsUndefined(argv[0]) || JS_IsNull(argv[0])) {
        return JS_NewInt32(ctx, 0);
    }
    
    // Accept any object as callback (functions are objects in JS)
    // The actual call will fail gracefully if not callable
    /* (a string: its code, run as a script in the global scope when the timer fires) */
    GCValue cb0 = argv[0];
    if ((!JS_IsObject(argv[0]) || timer_code_like(ctx, argv[0])) && !JS_IsFunction(ctx, argv[0])) {
        cb0 = timer_string_callback(ctx, argv[0], false);
        if (JS_IsException(cb0)) return cb0;
        if (!JS_IsFunction(ctx, cb0)) return JS_NewInt32(ctx, 0);
    }
    
    // Parse delay (default 0)
    unsigned long long delay = 0;
    if (argc >= 2) {
        double delay_ms;
        if (JS_ToFloat64(ctx, &delay_ms, argv[1]) == 0) {
            delay = (unsigned long long)(delay_ms > 0 ? delay_ms : 0);
        }
    }
    
    // Extract additional arguments
    GCValue args[MAX_TIMER_ARGS] = { [0 ... (MAX_TIMER_ARGS) - 1] = GC_UNDEFINED_INIT };
    int arg_count = 0;
    for (int i = 2; i < argc && arg_count < MAX_TIMER_ARGS; i++, arg_count++) {
        args[arg_count] = argv[i];
    }
    
    int id = add_timer(ctx, TIMER_TYPE_TIMEOUT, cb0, delay, arg_count, args);
    return JS_NewInt32(ctx, id);
}

// clearTimeout(id)
GCValue js_clear_timeout(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)ctx; (void)this_val;
    
    if (argc < 1) return JS_UNDEFINED;
    
    int32_t id;
    if (JS_ToInt32(ctx, &id, argv[0]) == 0 && id > 0) {
        clear_timer_by_id(id);
    }
    
    return JS_UNDEFINED;
}

// setInterval(callback, delay, ...args)
GCValue js_set_interval(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    
    if (argc < 1) return JS_NewInt32(ctx, 0);
    GCValue cbi = argv[0];
    if (!JS_IsFunction(ctx, argv[0])) { cbi = timer_string_callback(ctx, argv[0], true); if (JS_IsException(cbi)) return cbi; if (!JS_IsFunction(ctx, cbi)) return JS_NewInt32(ctx, 0); }
    
    // Parse delay (default 0 if not specified, but spec says at least 4ms for intervals)
    unsigned long long delay = 4;  // Minimum 4ms per HTML spec
    if (argc >= 2) {
        double delay_ms;
        if (JS_ToFloat64(ctx, &delay_ms, argv[1]) == 0) {
            delay = (unsigned long long)(delay_ms > 4 ? delay_ms : 4);
        }
    }
    
    // Extract additional arguments
    GCValue args[MAX_TIMER_ARGS] = { [0 ... (MAX_TIMER_ARGS) - 1] = GC_UNDEFINED_INIT };
    int arg_count = 0;
    for (int i = 2; i < argc && arg_count < MAX_TIMER_ARGS; i++, arg_count++) {
        args[arg_count] = argv[i];
    }
    
    int id = add_timer(ctx, TIMER_TYPE_INTERVAL, cbi, delay, arg_count, args);
    return JS_NewInt32(ctx, id);
}

// clearInterval(id)
GCValue js_clear_interval(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)ctx; (void)this_val;
    
    if (argc < 1) return JS_UNDEFINED;
    
    int32_t id;
    if (JS_ToInt32(ctx, &id, argv[0]) == 0 && id > 0) {
        clear_timer_by_id(id);
    }
    
    return JS_UNDEFINED;
}

/* The frame interval of requestAnimationFrame, in page time: the display's
 * refresh when the tab knows it (timer_set_display_ms: 2 ms at 500 Hz, as
 * Chrome begins its frames at vsync; a callback still waits for the last
 * frame to reach the GPU process, so a page slower than that gets as many
 * as it can make), else 16 ms; CYBER_RAF_MS sets it (test runs). */
static unsigned long long g_display_ms;
void timer_set_display_ms(double ms) {
    long long v = ms > 0.0 ? llround(ms) : 0;
    g_display_ms = v < 2 ? (v > 0 ? 2 : 0) : v > 16 ? 16 : (unsigned long long)v;
}
static unsigned long long raf_frame_ms(void) {
    static unsigned long long ms;
    if (!ms) {
        const char *e = getenv("CYBER_RAF_MS");
        int v = e ? atoi(e) : 0;
        ms = v >= 1 && v <= 1000 ? (unsigned long long)v : ~0ull;
    }
    return ms != ~0ull ? ms : g_display_ms ? g_display_ms : 16ull;
}
unsigned long long timer_frame_ms(void) { return raf_frame_ms(); }
/* The last frame's time (performance.now()'s timeline), and the time a frame's work sees: that frame's while its
 * interval lasts, the live time once it is over (no frame is running, as when nothing asks for one) */
double g_frame_ts = -1;
double timer_frame_now(void) {
    extern double g_performance_time_origin;
    extern double performance_get_time_ms(void);
    double live = performance_get_time_ms() + (double)JS_time_offset_ms - g_performance_time_origin;
    if (g_frame_ts >= 0 && live >= g_frame_ts && live - g_frame_ts < (double)raf_frame_ms()) return g_frame_ts;
    /* (no frame running: this moment the time, for as long as a frame would last, so reads in one task agree) */
    g_frame_ts = live;
    return live;
}

static unsigned long long g_anim_wake_at;   /* (the frame a wake is set for: none once it has come) */
static GCValue anim_wake_noop(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)ctx; (void)this_val; (void)argc; (void)argv;
    g_anim_wake_at = 0;
    return JS_UNDEFINED;
}

/* A frame for running transitions and animations (anim_api.c): a turn at
 * the next frame time, which virtual time skips to when the page is idle. */
void timer_anim_wake(JSContextHandle ctx) {
    unsigned long long now = page_time_ms();
    if (g_anim_wake_at > now) return;
    unsigned long long frame = (now / raf_frame_ms() + 1) * raf_frame_ms();
    if (add_timer(ctx, TIMER_TYPE_RAF, JS_NewCFunction(ctx, anim_wake_noop, "", 0), frame - now, 0, NULL))
        g_anim_wake_at = frame;
}

// requestAnimationFrame(callback)
GCValue js_request_animation_frame(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
        return JS_NewInt32(ctx, 0);
    }
    
    /* Frames come every 16 ms of page time: the callback runs at the next
     * frame, with every other callback requested before it.  (A delay of 0
     * ran a page's frame loop on every event-loop turn: YouTube's scheduler
     * ran 10,000 frames in one load.)  Virtual time skips to the frame when
     * the page is otherwise idle. */
    unsigned long long now = page_time_ms();
    unsigned long long frame = (now / raf_frame_ms() + 1) * raf_frame_ms();
    int id = add_timer(ctx, TIMER_TYPE_RAF, argv[0], frame - now, 0, NULL);
    return JS_NewInt32(ctx, id);
}

// cancelAnimationFrame(id)
GCValue js_cancel_animation_frame(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)ctx; (void)this_val;
    
    if (argc < 1) return JS_UNDEFINED;
    
    int32_t id;
    if (JS_ToInt32(ctx, &id, argv[0]) == 0 && id > 0) {
        clear_timer_by_id(id);
    }
    
    return JS_UNDEFINED;
}

// requestIdleCallback(callback, options)
GCValue js_request_idle_callback(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
        return JS_NewInt32(ctx, 0);
    }
    
    // Parse timeout from options (default 0).  Note: the timeout is only a
    // maximum-wait guarantee â an idle callback must fire as soon as the
    // browser is idle, NOT after `timeout` ms.  Firing it as a plain timer of
    // `timeout` ms starves scheduler queues that depend on prompt idle
    // dispatch (YouTube's priority-0 jobs never ran, hanging page lifecycle).
    unsigned long long timeout = 0;
    if (argc >= 2 && JS_IsObject(argv[1])) {
        GCValue timeout_val = JS_GetPropertyStr(ctx, argv[1], "timeout");
        double timeout_ms;
        if (JS_ToFloat64(ctx, &timeout_ms, timeout_val) == 0) {
            timeout = (unsigned long long)(timeout_ms > 0 ? timeout_ms : 0);
        }
    }
    (void)timeout;

    int id = add_timer(ctx, TIMER_TYPE_IDLE_CALLBACK, argv[0], 0, 0, NULL);
    return JS_NewInt32(ctx, id);
}

// cancelIdleCallback(id)
GCValue js_cancel_idle_callback(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)ctx; (void)this_val;
    
    if (argc < 1) return JS_UNDEFINED;
    
    int32_t id;
    if (JS_ToInt32(ctx, &id, argv[0]) == 0 && id > 0) {
        clear_timer_by_id(id);
    }
    
    return JS_UNDEFINED;
}


// ============================================================================
// Scheduler API Implementation (scheduler.postTask / scheduler.yield)
// ============================================================================

#define MAX_SCHEDULER_TASKS 256
#define SCHEDULER_TIME_SLICE_MS 8

typedef enum {
    SCHED_PRIO_USER_BLOCKING = 0,
    SCHED_PRIO_USER_VISIBLE = 1,
    SCHED_PRIO_BACKGROUND = 2,
    SCHED_PRIO_COUNT = 3
} SchedulerPriority;

typedef struct SchedulerTask {
    int id;
    int active;
    SchedulerPriority priority;
    unsigned long long scheduled_time;  /* earliest time the task may run */
    int callback_handle;
    int resolve_handle;
    int reject_handle;
    int arg_count;
    int arg_handles[MAX_TIMER_ARGS];
    struct SchedulerTask *next;
} SchedulerTask;

static SchedulerTask g_scheduler_tasks[MAX_SCHEDULER_TASKS];
static SchedulerTask *g_scheduler_queues[SCHED_PRIO_COUNT];
static int g_scheduler_initialized = 0;
static int g_scheduler_next_id = 1;

static void scheduler_state_ensure_initialized(void) {
    if (!g_scheduler_initialized) {
        memset(g_scheduler_tasks, 0, sizeof(g_scheduler_tasks));
        memset(g_scheduler_queues, 0, sizeof(g_scheduler_queues));
        g_scheduler_next_id = 1;
        g_scheduler_initialized = 1;
    }
}

static SchedulerTask* scheduler_task_alloc(void) {
    scheduler_state_ensure_initialized();
    for (int i = 0; i < MAX_SCHEDULER_TASKS; i++) {
        if (!g_scheduler_tasks[i].active) {
            memset(&g_scheduler_tasks[i], 0, sizeof(SchedulerTask));
            g_scheduler_tasks[i].active = 1;
            g_scheduler_tasks[i].callback_handle = -1;
            g_scheduler_tasks[i].resolve_handle = -1;
            g_scheduler_tasks[i].reject_handle = -1;
            return &g_scheduler_tasks[i];
        }
    }
    return NULL;
}

static void unroot_callback_handle(int handle) {
    release_callback(handle);
}

static void scheduler_task_free(SchedulerTask *task) {
    if (!task || !task->active) return;
    unroot_callback_handle(task->callback_handle);
    unroot_callback_handle(task->resolve_handle);
    unroot_callback_handle(task->reject_handle);
    for (int i = 0; i < task->arg_count; i++) {
        unroot_callback_handle(task->arg_handles[i]);
    }
    task->active = 0;
}

static SchedulerPriority scheduler_parse_priority(const char *s) {
    if (!s) return SCHED_PRIO_USER_VISIBLE;
    if (strcasecmp(s, "user-blocking") == 0) return SCHED_PRIO_USER_BLOCKING;
    if (strcasecmp(s, "background") == 0) return SCHED_PRIO_BACKGROUND;
    return SCHED_PRIO_USER_VISIBLE;
}

static void scheduler_insert_task(SchedulerTask *task) {
    if (!task) return;
    SchedulerTask **queue = &g_scheduler_queues[task->priority];
    SchedulerTask *prev = NULL;
    SchedulerTask *cur = *queue;
    while (cur && cur->scheduled_time <= task->scheduled_time) {
        prev = cur;
        cur = cur->next;
    }
    task->next = cur;
    if (prev) prev->next = task;
    else *queue = task;
}

static void scheduler_remove_task(SchedulerTask *task) {
    if (!task) return;
    SchedulerTask **queue = &g_scheduler_queues[task->priority];
    SchedulerTask *prev = NULL;
    SchedulerTask *cur = *queue;
    while (cur) {
        if (cur == task) {
            if (prev) prev->next = cur->next;
            else *queue = cur->next;
            cur->next = NULL;
            return;
        }
        prev = cur;
        cur = cur->next;
    }
}

static GCValue scheduler_create_promise(JSContextHandle ctx, int *out_resolve_handle, int *out_reject_handle) {
    GCValue resolving_funcs[2] = { [0 ... (2) - 1] = GC_UNDEFINED_INIT };
    GCValue promise = JS_NewPromiseCapability(ctx, resolving_funcs);
    *out_resolve_handle = store_callback(ctx, resolving_funcs[0]);
    *out_reject_handle = store_callback(ctx, resolving_funcs[1]);
    return promise;
}

static GCValue scheduler_post_task(JSContextHandle ctx, GCValue callback, const char *priority_str,
                                   unsigned long long delay, GCValue *args, int arg_count) {
    scheduler_state_ensure_initialized();
    if (!JS_IsFunction(ctx, callback)) {
        return JS_ThrowTypeError(ctx, "scheduler.postTask: callback must be a function");
    }
    SchedulerTask *task = scheduler_task_alloc();
    if (!task) {
        return JS_ThrowInternalError(ctx, "scheduler task queue full");
    }
    task->id = g_scheduler_next_id++;
    task->priority = scheduler_parse_priority(priority_str);
    task->scheduled_time = page_time_ms() + delay;
    task->callback_handle = store_callback(ctx, callback);
    GCValue promise = scheduler_create_promise(ctx, &task->resolve_handle, &task->reject_handle);
    task->arg_count = 0;
    for (int i = 0; i < arg_count && i < MAX_TIMER_ARGS; i++) {
        task->arg_handles[i] = store_callback(ctx, args[i]);
        task->arg_count++;
    }
    scheduler_insert_task(task);
    return promise;
}

static GCValue scheduler_yield(JSContextHandle ctx, const char *priority_str) {
    scheduler_state_ensure_initialized();
    SchedulerTask *task = scheduler_task_alloc();
    if (!task) {
        return JS_ThrowInternalError(ctx, "scheduler task queue full");
    }
    task->id = g_scheduler_next_id++;
    task->priority = scheduler_parse_priority(priority_str);
    task->scheduled_time = page_time_ms();
    GCValue promise = scheduler_create_promise(ctx, &task->resolve_handle, &task->reject_handle);
    /* No callback: yield resolves with undefined once the task is processed. */
    scheduler_insert_task(task);
    return promise;
}

int scheduler_process_tasks(JSContextHandle ctx) {
    scheduler_state_ensure_initialized();
    unsigned long long start = page_time_ms();
    unsigned long long now = start;
    int processed = 0;
    bool keep_going = true;
    while (keep_going) {
        keep_going = false;
        for (int p = 0; p < SCHED_PRIO_COUNT; p++) {
            SchedulerTask *task = g_scheduler_queues[p];
            while (task && task->scheduled_time <= now) {
                /* Respect the time slice so scheduler tasks don't starve the rendering loop. */
                if (page_time_ms() - start >= SCHEDULER_TIME_SLICE_MS) {
                    return processed;
                }
                scheduler_remove_task(task);

                GCValue callback = get_callback(task->callback_handle);
                GCValue sargs[MAX_TIMER_ARGS] = { [0 ... (MAX_TIMER_ARGS) - 1] = GC_UNDEFINED_INIT };
                int sarg_count = task->arg_count;
                for (int i = 0; i < sarg_count; i++) {
                    sargs[i] = get_callback(task->arg_handles[i]);
                }

                GCValue resolve = get_callback(task->resolve_handle);
                GCValue reject = get_callback(task->reject_handle);

                if (JS_IsFunction(ctx, callback)) {
                    GCValue result = JS_Call(ctx, callback, JS_UNDEFINED, sarg_count, sargs);
                    if (JS_IsException(result)) {
                        GCValue exc = JS_GetException(ctx);
                        if (JS_IsFunction(ctx, reject)) {
                            JS_Call(ctx, reject, JS_UNDEFINED, 1, &exc);
                        }
                    } else {
                        if (JS_IsFunction(ctx, resolve)) {
                            JS_Call(ctx, resolve, JS_UNDEFINED, 1, &result);
                        }
                    }
                } else if (JS_IsFunction(ctx, resolve)) {
                    /* scheduler.yield: resolve with undefined. */
                    GCValue undef = JS_UNDEFINED;
                    JS_Call(ctx, resolve, JS_UNDEFINED, 1, &undef);
                }

                scheduler_task_free(task);
                processed++;
                now = page_time_ms();

                task = g_scheduler_queues[p]; /* head may have changed */
            }
            if (g_scheduler_queues[p] && g_scheduler_queues[p]->scheduled_time <= now) {
                keep_going = true; /* higher-priority queue may have new eligible tasks */
            }
        }
    }
    return processed;
}

void scheduler_reset(void) {
    scheduler_state_ensure_initialized();
    for (int i = 0; i < MAX_SCHEDULER_TASKS; i++) {
        if (g_scheduler_tasks[i].active) {
            scheduler_task_free(&g_scheduler_tasks[i]);
        }
    }
    memset(g_scheduler_tasks, 0, sizeof(g_scheduler_tasks));
    memset(g_scheduler_queues, 0, sizeof(g_scheduler_queues));
    g_scheduler_next_id = 1;
}

// scheduler.postTask(callback, options)
GCValue js_scheduler_post_task(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
        return JS_ThrowTypeError(ctx, "scheduler.postTask requires a callback function");
    }
    GCValue callback = argv[0];
    const char *priority = "user-visible";
    const char *prio_str = NULL;
    unsigned long long delay = 0;
    GCValue args[MAX_TIMER_ARGS] = { [0 ... (MAX_TIMER_ARGS) - 1] = GC_UNDEFINED_INIT };
    int arg_count = 0;

    if (argc >= 2 && JS_IsObject(argv[1])) {
        GCValue prio_val = JS_GetPropertyStr(ctx, argv[1], "priority");
        prio_str = JS_IsString(prio_val) ? JS_ToCString(ctx, prio_val) : NULL;
        if (prio_str) {
            priority = prio_str;
        }
        GCValue delay_val = JS_GetPropertyStr(ctx, argv[1], "delay");
        double delay_ms = 0;
        if (JS_IsNumber(delay_val) && JS_ToFloat64(ctx, &delay_ms, delay_val) == 0) {
            if (delay_ms > 0) delay = (unsigned long long)delay_ms;
        }
        GCValue args_val = JS_GetPropertyStr(ctx, argv[1], "args");
        if (JS_IsArray(ctx, args_val)) {
            int32_t len = 0;
            JS_ToInt32(ctx, &len, JS_GetPropertyStr(ctx, args_val, "length"));
            if (len > MAX_TIMER_ARGS) len = MAX_TIMER_ARGS;
            for (int32_t i = 0; i < len; i++) {
                args[arg_count++] = JS_GetPropertyUint32(ctx, args_val, (uint32_t)i);
            }
        }
    }

    GCValue result = scheduler_post_task(ctx, callback, priority, delay, args, arg_count);
    if (prio_str) JS_FreeCString(ctx, prio_str);
    return result;
}

// scheduler.yield(options)
GCValue js_scheduler_yield(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    const char *priority = "user-visible";
    const char *prio_str = NULL;
    if (argc >= 1 && JS_IsObject(argv[0])) {
        GCValue prio_val = JS_GetPropertyStr(ctx, argv[0], "priority");
        prio_str = JS_IsString(prio_val) ? JS_ToCString(ctx, prio_val) : NULL;
        if (prio_str) {
            priority = prio_str;
        }
    }
    GCValue result = scheduler_yield(ctx, priority);
    if (prio_str) JS_FreeCString(ctx, prio_str);
    return result;
}

/* quickjs.c's js_host_queue_task: fn queued as a task (a timer due now), as
 * a dynamic import() continues once its fetch is in. */
bool timer_queue_task(JSContextHandle ctx, GCValue fn) {
    g_add_task_src = 1;
    bool ok = add_timer(ctx, TIMER_TYPE_TIMEOUT, fn, 0, 0, NULL) > 0;
    g_add_task_src = 0;
    return ok;
}

/* __cyberQueueTask(fn): fn queued as a task of the browser's (a port message's, dom_events.js task), which the
 * parser's timer hold lets run */
GCValue js_cyber_queue_task(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_ThrowTypeError(ctx, "__cyberQueueTask: not a function");
    timer_queue_task(ctx, argv[0]);
    return JS_UNDEFINED;
}
