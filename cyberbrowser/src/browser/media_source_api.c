/* Media Source Extensions and media element playback.
 *
 * MediaSource / SourceBuffer keep their media in a MediaBuffer
 * (src/media/media_buffer.h: demux, buffered ranges, decode).  A video
 * element whose src is a MediaSource's object URL gets a player here: the
 * playback clock, readyState and the media events (loadedmetadata, canplay,
 * playing, timeupdate, waiting, ...).  Events are queued as tasks and fired
 * from media_tick(), at the top of an event-loop turn, like a browser's
 * media task source; appendBuffer()'s update events come the same way.
 * Audio is demuxed (its buffered ranges gate playback) but not played.
 *
 * Any other media element with something to play has a player too (plain):
 * the HTML load algorithm over one resource, fetched whole on a background
 * request (no data until it has all arrived) and demuxed into a MediaBuffer
 * of its own. */
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <time.h>
#include <math.h>
#include "det_clock.h"
#include <quickjs.h>
#include <quickjs_gc_unified.h>
#include "browser_api_impl.h"
#include "browser_api_impl_types.h"
#include "browser_api_impl_handle_helpers.h"
#include "browser_api_impl_internal.h"
#include "image_cache.h"
#include "html_dom.h"
#include "css_parser.h"
#include "gc_value_helpers.h"
#include "platform.h"
#include "dom_wrap.h"
#include "media/media_buffer.h"
#include "media/audio_out.h"
#include "js_quickjs.h"
#include <pthread.h>
#include <windows.h>
void media_video_thread_sync(void);
#include "dom_query.h"
#include "cyber_env.h"
#include <stdio.h>

// ============================================================================
// Classes
// ============================================================================

void js_media_source_finalizer(JSRuntimeHandle rt, GCValue val) {
    (void)rt;
    (void)val;
}

void js_media_source_mark(JSRuntimeHandle rt, GCValue val, JS_MarkFunc *mark_func) {
    GCHandle ms_handle = JS_GetOpaqueHandle(val, js_media_source_class_id);
    if (ms_handle == GC_HANDLE_NULL) return;
    mark_func(rt, ms_handle);
    MediaSourceData *ms = (MediaSourceData *)gc_deref(ms_handle);
    if (!ms) return;
    JS_MarkValue(rt, ms->onsourceopen, mark_func);
    JS_MarkValue(rt, ms->onsourceended, mark_func);
    JS_MarkValue(rt, ms->onsourceclose, mark_func);
}

void js_source_buffer_finalizer(JSRuntimeHandle rt, GCValue val) {
    (void)rt;
    GCHandle sb_handle = JS_GetOpaqueHandle(val, js_source_buffer_class_id);
    if (sb_handle != GC_HANDLE_NULL) {
        SourceBufferData *sb = (SourceBufferData *)gc_deref(sb_handle);
        if (sb && sb->mb) {
            media_buffer_destroy(sb->mb);
            sb->mb = NULL;
        }
    }
}

void js_source_buffer_mark(JSRuntimeHandle rt, GCValue val, JS_MarkFunc *mark_func) {
    GCHandle sb_handle = JS_GetOpaqueHandle(val, js_source_buffer_class_id);
    if (sb_handle == GC_HANDLE_NULL) return;
    mark_func(rt, sb_handle);
    SourceBufferData *sb = (SourceBufferData *)gc_deref(sb_handle);
    if (!sb) return;
    JS_MarkValue(rt, sb->onupdatestart, mark_func);
    JS_MarkValue(rt, sb->onupdate, mark_func);
    JS_MarkValue(rt, sb->onupdateend, mark_func);
    JS_MarkValue(rt, sb->onerror, mark_func);
    JS_MarkValue(rt, sb->onabort, mark_func);
}

JSClassDef js_media_source_class_def = {
    .class_name = "MediaSource",
    .finalizer = js_media_source_finalizer,
    .gc_mark   = js_media_source_mark,
};

JSClassDef js_source_buffer_class_def = {
    .class_name = "SourceBuffer",
    .finalizer = js_source_buffer_finalizer,
    .gc_mark   = js_source_buffer_mark,
};

/* CYBER_MEDIA_LOG=1: appends, ranges and player state on stderr. */
static bool media_log_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = cyber_getenv("CYBER_MEDIA_LOG");
        on = e && e[0] == '1';
    }
    return on;
}
#define MEDIA_LOG(...) do { if (media_log_on()) { extern double cyber_wall_ms_now(void); fprintf(stderr, "[media] %.1f ", cyber_wall_ms_now()); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static MediaBuffer *sb_media(GCValue sb_obj) {
    SourceBufferData *sb = (SourceBufferData *)gc_deref(JS_GetOpaqueHandle(sb_obj, js_source_buffer_class_id));
    return sb ? sb->mb : NULL;
}

// ============================================================================
// Media tasks: events fired at the top of the next event-loop turn
// ============================================================================

enum { SETTLE_NONE, SETTLE_RESOLVE, SETTLE_ABORT, SETTLE_UNSUPPORTED };

typedef struct MediaTask {
    GCValue target;             /* rooted while queued */
    char type[24];              /* (empty: no event, only the settling) */
    bool clear_updating;        /* SourceBuffer: updating = false first */
    int settle;                 /* play() promises settled after the event */
    GCValue waiters;            /* rooted: their [resolve, reject, ...] */
} MediaTask;

static MediaTask *g_tasks;
static int g_ntasks, g_captasks;

static void root_value(GCValue v, bool add) {
    if (!GC_IS_REFERENCE(v)) return;
    GCHandle h = GC_VALUE_GET_HANDLE(v);
    if (h == GC_HANDLE_NULL) return;
    if (add) gc_add_root(h); else gc_remove_root(h);
}

static void media_queue_event(GCValue target, const char *type, bool clear_updating) {
    if (g_ntasks == g_captasks) {
        int nc = g_captasks ? g_captasks * 2 : 64;
        MediaTask *t = (MediaTask *)realloc(g_tasks, (size_t)nc * sizeof(MediaTask));
        if (!t) return;
        g_tasks = t;
        g_captasks = nc;
    }
    MediaTask *t = &g_tasks[g_ntasks++];
    t->target = target;
    snprintf(t->type, sizeof(t->type), "%s", type);
    t->clear_updating = clear_updating;
    t->settle = SETTLE_NONE;
    t->waiters = JS_UNDEFINED;
    root_value(target, true);
}

/* target.dispatchEvent(new Event(type)) */
static void media_fire(JSContextHandle ctx, GCValue target, const char *type) {
    MEDIA_LOG("event %s", type);
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue ctor = JS_GetPropertyStr(ctx, global, "Event");
    GCValue dispatch = JS_GetPropertyStr(ctx, target, "dispatchEvent");
    if (!JS_IsFunction(ctx, ctor) || !JS_IsFunction(ctx, dispatch)) return;
    GCValue name = JS_NewString(ctx, type);
    GCValue ev = JS_CallConstructor(ctx, ctor, 1, &name);
    if (JS_IsException(ev)) { JS_GetException(ctx); return; }
    GCValue r = JS_Call(ctx, dispatch, target, 1, &ev);
    if (JS_IsException(r)) JS_GetException(ctx);
}

/* A TimeRanges object over ranges[0..n). */
static GCValue time_ranges_at(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv,
                              const char *which) {
    uint32_t i = 0;
    if (argc > 0) JS_ToUint32(ctx, &i, argv[0]);
    GCValue a = JS_GetPropertyStr(ctx, this_val, which);
    uint32_t n = 0;
    JS_ToUint32(ctx, &n, JS_GetPropertyStr(ctx, a, "length"));
    if (i >= n) return JS_ThrowRangeError(ctx, "IndexSizeError: index out of range");
    return JS_GetPropertyUint32(ctx, a, i);
}

static GCValue time_ranges_start(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    return time_ranges_at(ctx, this_val, argc, argv, "__starts");
}

static GCValue time_ranges_end(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    return time_ranges_at(ctx, this_val, argc, argv, "__ends");
}

static GCValue make_time_ranges(JSContextHandle ctx, const MediaRange *r, int n) {
    GCValue tr = JS_NewObject(ctx);
    GCValue starts = JS_NewArray(ctx), ends = JS_NewArray(ctx);
    for (int i = 0; i < n; i++) {
        JS_SetPropertyUint32(ctx, starts, (uint32_t)i, JS_NewFloat64(ctx, r[i].start));
        JS_SetPropertyUint32(ctx, ends, (uint32_t)i, JS_NewFloat64(ctx, r[i].end));
    }
    JS_SetPropertyStr(ctx, tr, "__starts", starts);
    JS_SetPropertyStr(ctx, tr, "__ends", ends);
    JS_SetPropertyStr(ctx, tr, "length", JS_NewInt32(ctx, n));
    JS_SetPropertyStr(ctx, tr, "start", JS_NewCFunction(ctx, time_ranges_start, "start", 1));
    JS_SetPropertyStr(ctx, tr, "end", JS_NewCFunction(ctx, time_ranges_end, "end", 1));
    return tr;
}

#define MAX_RANGES 64

/* (MSE: a SourceBuffer no longer in its MediaSource's sourceBuffers, "removed from the parent media source") */
static bool sb_removed(JSContextHandle ctx, GCValue sb_obj) {
    GCValue ms_obj = JS_GetPropertyStr(ctx, sb_obj, "__mediaSource");
    if (!JS_IsObject(ms_obj)) return true;
    GCValue arr = JS_GetPropertyStr(ctx, ms_obj, "__sourceBuffers");
    int32_t len = 0;
    JS_ToInt32(ctx, &len, JS_GetPropertyStr(ctx, arr, "length"));
    for (int32_t i = 0; i < len; i++)
        if (JS_VALUE_GET_HANDLE(JS_GetPropertyUint32(ctx, arr, (uint32_t)i)) == JS_VALUE_GET_HANDLE(sb_obj)) return false;
    return true;
}
static int ms_state(GCValue ms_obj) {
    MediaSourceDataHandle ms = JS_GetOpaqueHandle(ms_obj, js_media_source_class_id);
    return SAFE_IS_NULL(ms) ? 0 : SAFE_GET_OR(ms, MediaSourceDataHandle, ready_state, 0);
}
/* (an ended MediaSource an append, a remove or a change of its buffers' state reopens: sourceopen) */
static void ms_reopen(JSContextHandle ctx, GCValue sb_obj) {
    GCValue ms_obj = JS_GetPropertyStr(ctx, sb_obj, "__mediaSource");
    if (!JS_IsObject(ms_obj)) return;
    MediaSourceDataHandle ms = JS_GetOpaqueHandle(ms_obj, js_media_source_class_id);
    if (SAFE_IS_NULL(ms) || SAFE_GET_OR(ms, MediaSourceDataHandle, ready_state, 0) != 2) return;
    SAFE_SET(ms, MediaSourceDataHandle, ready_state, 1);
    media_queue_event(ms_obj, "sourceopen", false);
}
/* (whether any of a MediaSource's SourceBuffers is updating) */
static bool ms_any_updating(JSContextHandle ctx, GCValue ms_obj) {
    GCValue arr = JS_GetPropertyStr(ctx, ms_obj, "__sourceBuffers");
    int32_t len = 0;
    JS_ToInt32(ctx, &len, JS_GetPropertyStr(ctx, arr, "length"));
    for (int32_t i = 0; i < len; i++) {
        SourceBufferDataHandle sb = JS_GetOpaqueHandle(JS_GetPropertyUint32(ctx, arr, (uint32_t)i), js_source_buffer_class_id);
        if (!SAFE_IS_NULL(sb) && SAFE_GET_OR(sb, SourceBufferDataHandle, updating, 0)) return true;
    }
    return false;
}
/* (an update cut short, abort() or removeSourceBuffer(): its update and updateend not to come; abort, then updateend) */
static void sb_abort_update(GCValue sb_obj) {
    SourceBufferDataHandle sb = JS_GetOpaqueHandle(sb_obj, js_source_buffer_class_id);
    if (SAFE_IS_NULL(sb) || !SAFE_GET_OR(sb, SourceBufferDataHandle, updating, 0)) return;
    int k = 0;
    for (int i = 0; i < g_ntasks; i++) {
        MediaTask *t = &g_tasks[i];
        if (JS_VALUE_GET_HANDLE(t->target) == JS_VALUE_GET_HANDLE(sb_obj) && t->settle == SETTLE_NONE &&
            (!strcmp(t->type, "update") || !strcmp(t->type, "updateend"))) { root_value(t->target, false); continue; }
        g_tasks[k++] = *t;
    }
    g_ntasks = k;
    SAFE_SET(sb, SourceBufferDataHandle, updating, 0);
    media_queue_event(sb_obj, "abort", false);
    media_queue_event(sb_obj, "updateend", false);
}

// ============================================================================
// MediaSource
// ============================================================================

GCValue js_media_source_constructor(JSContextHandle ctx, GCValue new_target, int argc, GCValue *argv) {
    (void)new_target; (void)argc; (void)argv;
    MediaSourceDataHandle ms = media_source_create(ctx);
    if (SAFE_IS_NULL(ms)) return JS_ThrowTypeError(ctx, "Invalid MediaSource");

    GCValue obj = JS_NewObjectClass(ctx, js_media_source_class_id);
    JS_SetOpaqueHandle(obj, ms);

    // Register a stable blob URL for this MediaSource
    GCValue url_args[1] = { obj };
    GCValue blob_url = js_url_create_object_url(ctx, JS_UNDEFINED, 1, url_args);
    const char *url_str = JS_ToCString(ctx, blob_url);
    if (url_str) {
        JS_SetPropertyStr(ctx, obj, "url", JS_NewString(ctx, url_str));
        JS_SetPropertyStr(ctx, obj, "__blobUrl", JS_NewString(ctx, url_str));
    }

    // Initialize source buffer lists
    GCValue lists_[2] = { JS_NewArray(ctx), JS_NewArray(ctx) };
    js_media_make_event_target(ctx, lists_[0]);
    js_media_make_event_target(ctx, lists_[1]);
    JS_SetPropertyStr(ctx, obj, "__sourceBuffers", lists_[0]);
    JS_SetPropertyStr(ctx, obj, "__activeSourceBuffers", lists_[1]);

    return obj;
}

// SourceBuffer constructor (internal use)
GCValue js_source_buffer_constructor(JSContextHandle ctx, GCValue new_target, int argc, GCValue *argv) {
    (void)new_target;
    SourceBufferDataHandle sb = source_buffer_create(ctx);
    if (SAFE_IS_NULL(sb)) return JS_ThrowTypeError(ctx, "Invalid SourceBuffer");

    const char *mime_type = argc > 0 ? JS_ToCString(ctx, argv[0]) : NULL;
    if (mime_type) SAFE_SET_STR(sb, SourceBufferDataHandle, mime_type, mime_type);
    SourceBufferData *d = (SourceBufferData *)gc_deref(sb);
    if (d) d->mb = media_buffer_create(mime_type ? mime_type : "");

    GCValue obj = JS_NewObjectClass(ctx, js_source_buffer_class_id);
    JS_SetOpaqueHandle(obj, sb);
    return obj;
}

// MediaSource.isTypeSupported(static)
GCValue js_media_source_is_type_supported(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 1) return JS_FALSE;
    const char *mime_type = JS_ToCString(ctx, argv[0]);
    return JS_NewBool(ctx, mime_type && media_type_supported(mime_type));
}

static void list_push(JSContextHandle ctx, GCValue arr, GCValue v) {
    int32_t len = 0;
    JS_ToInt32(ctx, &len, JS_GetPropertyStr(ctx, arr, "length"));
    JS_SetPropertyUint32(ctx, arr, (uint32_t)len, v);
}

// MediaSource.prototype.addSourceBuffer
GCValue js_media_source_add_source_buffer(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    MediaSourceDataHandle ms = JS_GetOpaqueHandle2(ctx, this_val, js_media_source_class_id);
    if (SAFE_IS_NULL(ms)) return JS_ThrowTypeError(ctx, "Invalid MediaSource");
    if (argc < 1) return JS_ThrowTypeError(ctx, "requires at least 1 argument(s)");
    const char *mime_type = JS_ToCString(ctx, argv[0]);
    if (!mime_type) return JS_EXCEPTION;
    if (!mime_type[0]) return JS_ThrowTypeError(ctx, "Failed to execute 'addSourceBuffer' on 'MediaSource': The type provided is empty.");
    MEDIA_LOG("addSourceBuffer(%s) supported=%d", mime_type, media_type_supported(mime_type));
    if (!media_type_supported(mime_type))
        return throw_dom_exception(ctx, "NotSupportedError", "Failed to execute 'addSourceBuffer' on 'MediaSource': The type provided is unsupported.");
    if (SAFE_GET_OR(ms, MediaSourceDataHandle, ready_state, 0) != 1)
        return throw_dom_exception(ctx, "InvalidStateError", "Failed to execute 'addSourceBuffer' on 'MediaSource': The MediaSource's readyState is not 'open'.");

    GCValue sb_args[1] = { JS_NewString(ctx, mime_type) };
    GCValue sb = js_source_buffer_constructor(ctx, JS_UNDEFINED, 1, sb_args);
    if (JS_IsException(sb)) return sb;
    JS_SetPropertyStr(ctx, sb, "mimeType", JS_NewString(ctx, mime_type));
    JS_SetPropertyStr(ctx, sb, "__mediaSource", this_val);

    list_push(ctx, JS_GetPropertyStr(ctx, this_val, "__sourceBuffers"), sb);
    list_push(ctx, JS_GetPropertyStr(ctx, this_val, "__activeSourceBuffers"), sb);
    return sb;
}

// MediaSource.prototype.removeSourceBuffer
GCValue js_media_source_remove_source_buffer(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (argc < 1) return JS_ThrowTypeError(ctx, "Failed to execute 'removeSourceBuffer' on 'MediaSource': 1 argument required, but only 0 present.");
    if (SAFE_IS_NULL(JS_GetOpaqueHandle(argv[0], js_source_buffer_class_id)))
        return JS_ThrowTypeError(ctx, "Failed to execute 'removeSourceBuffer' on 'MediaSource': parameter 1 is not of type 'SourceBuffer'.");
    {
        GCValue own = JS_GetPropertyStr(ctx, argv[0], "__mediaSource");
        if (JS_VALUE_GET_HANDLE(own) != JS_VALUE_GET_HANDLE(this_val) || sb_removed(ctx, argv[0]))
            return throw_dom_exception(ctx, "NotFoundError", "Failed to execute 'removeSourceBuffer' on 'MediaSource': The SourceBuffer provided is not contained in this MediaSource.");
    }
    sb_abort_update(argv[0]);
    static const char *const lists[] = { "__sourceBuffers", "__activeSourceBuffers" };
    for (int l = 0; l < 2; l++) {
        GCValue arr = JS_GetPropertyStr(ctx, this_val, lists[l]);
        int32_t len = 0;
        JS_ToInt32(ctx, &len, JS_GetPropertyStr(ctx, arr, "length"));
        uint32_t k = 0;
        for (int32_t i = 0; i < len; i++) {
            GCValue v = JS_GetPropertyUint32(ctx, arr, (uint32_t)i);
            if (JS_VALUE_GET_HANDLE(v) != JS_VALUE_GET_HANDLE(argv[0]))
                JS_SetPropertyUint32(ctx, arr, k++, v);
        }
        JS_SetPropertyStr(ctx, arr, "length", JS_NewInt32(ctx, (int32_t)k));
    }
    return JS_UNDEFINED;
}

// MediaSource.prototype.endOfStream
GCValue js_media_source_end_of_stream(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    MediaSourceDataHandle ms = JS_GetOpaqueHandle2(ctx, this_val, js_media_source_class_id);
    if (SAFE_IS_NULL(ms)) return JS_ThrowTypeError(ctx, "Invalid MediaSource");
    if (argc > 0 && !JS_IsUndefined(argv[0])) {
        const char *e = JS_ToCString(ctx, argv[0]);
        if (!e) return JS_EXCEPTION;
        bool ok = !strcmp(e, "network") || !strcmp(e, "decode");
        JS_FreeCString(ctx, e);
        if (!ok) return JS_ThrowTypeError(ctx, "Failed to execute 'endOfStream' on 'MediaSource': The provided value is not a valid enum value of type EndOfStreamError.");
    }
    if (SAFE_GET_OR(ms, MediaSourceDataHandle, ready_state, 0) != 1)
        return throw_dom_exception(ctx, "InvalidStateError", "Failed to execute 'endOfStream' on 'MediaSource': The MediaSource's readyState is not 'open'.");
    if (ms_any_updating(ctx, this_val))
        return throw_dom_exception(ctx, "InvalidStateError", "Failed to execute 'endOfStream' on 'MediaSource': The 'updating' attribute is true on one or more of this MediaSource's SourceBuffers.");
    SAFE_SET(ms, MediaSourceDataHandle, ready_state, 2); // ended
    /* The duration becomes the end of what is buffered. */
    double end = 0.0;
    GCValue arr = JS_GetPropertyStr(ctx, this_val, "__activeSourceBuffers");
    int32_t len = 0;
    JS_ToInt32(ctx, &len, JS_GetPropertyStr(ctx, arr, "length"));
    for (int32_t i = 0; i < len; i++) {
        MediaRange r[MAX_RANGES];
        int n = media_buffer_ranges(sb_media(JS_GetPropertyUint32(ctx, arr, (uint32_t)i)), r, MAX_RANGES);
        if (n > 0 && r[n - 1].end > end) end = r[n - 1].end;
    }
    if (end > 0.0) SAFE_SET(ms, MediaSourceDataHandle, duration, end);
    media_queue_event(this_val, "sourceended", false);
    return JS_UNDEFINED;
}

// MediaSource.readyState getter
GCValue js_media_source_get_ready_state(JSContextHandle ctx, GCValue this_val) {
    MediaSourceDataHandle ms = JS_GetOpaqueHandle2(ctx, this_val, js_media_source_class_id);
    if (SAFE_IS_NULL(ms)) return JS_ThrowTypeError(ctx, "Invalid MediaSource");
    static const char *states[] = {"closed", "open", "ended"};
    int state = SAFE_GET_OR(ms, MediaSourceDataHandle, ready_state, 0);
    return JS_NewString(ctx, state >= 0 && state < 3 ? states[state] : "closed");
}

// MediaSource.duration getter/setter
GCValue js_media_source_get_duration(JSContextHandle ctx, GCValue this_val) {
    MediaSourceDataHandle ms = JS_GetOpaqueHandle2(ctx, this_val, js_media_source_class_id);
    if (SAFE_IS_NULL(ms)) return JS_ThrowTypeError(ctx, "Invalid MediaSource");
    if (SAFE_GET_OR(ms, MediaSourceDataHandle, ready_state, 0) == 0) return JS_NewFloat64(ctx, NAN);
    return JS_NewFloat64(ctx, SAFE_GET_OR(ms, MediaSourceDataHandle, duration, NAN));
}

GCValue js_media_source_set_duration(JSContextHandle ctx, GCValue this_val, GCValue val) {
    MediaSourceDataHandle ms = JS_GetOpaqueHandle2(ctx, this_val, js_media_source_class_id);
    if (SAFE_IS_NULL(ms)) return JS_ThrowTypeError(ctx, "Invalid MediaSource");
    double duration;
    if (JS_ToFloat64(ctx, &duration, val)) return JS_EXCEPTION;
    if (isnan(duration) || duration < 0) return JS_ThrowTypeError(ctx, "Failed to set the 'duration' property on 'MediaSource': The value provided is negative or NaN.");
    if (SAFE_GET_OR(ms, MediaSourceDataHandle, ready_state, 0) != 1)
        return throw_dom_exception(ctx, "InvalidStateError", "Failed to set the 'duration' property on 'MediaSource': The MediaSource's readyState is not 'open'.");
    if (ms_any_updating(ctx, this_val))
        return throw_dom_exception(ctx, "InvalidStateError", "Failed to set the 'duration' property on 'MediaSource': The 'updating' attribute is true on one or more of this MediaSource's SourceBuffers.");
    SAFE_SET(ms, MediaSourceDataHandle, duration, duration);
    GCValue video = JS_GetPropertyStr(ctx, this_val, "__mediaElement");
    if (JS_IsObject(video)) media_queue_event(video, "durationchange", false);
    return JS_UNDEFINED;
}

// MediaSource.sourceBuffers getter
GCValue js_media_source_get_source_buffers(JSContextHandle ctx, GCValue this_val) {
    GCValue arr = JS_GetPropertyStr(ctx, this_val, "__sourceBuffers");
    if (JS_IsUndefined(arr) || JS_IsNull(arr) || !JS_IsObject(arr)) {
        arr = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, this_val, "__sourceBuffers", arr);
    }
    return arr;
}

// MediaSource.activeSourceBuffers getter
GCValue js_media_source_get_active_source_buffers(JSContextHandle ctx, GCValue this_val) {
    GCValue arr = JS_GetPropertyStr(ctx, this_val, "__activeSourceBuffers");
    if (JS_IsUndefined(arr) || JS_IsNull(arr) || !JS_IsObject(arr)) {
        arr = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, this_val, "__activeSourceBuffers", arr);
    }
    return arr;
}

const JSCFunctionListEntry js_media_source_proto_funcs[] = {
    JS_CFUNC_DEF("addSourceBuffer", 1, js_media_source_add_source_buffer),
    JS_CFUNC_DEF("removeSourceBuffer", 1, js_media_source_remove_source_buffer),
    JS_CFUNC_DEF("endOfStream", 0, js_media_source_end_of_stream),
    JS_CGETSET_DEF("readyState", js_media_source_get_ready_state, NULL),
    JS_CGETSET_DEF("duration", js_media_source_get_duration, js_media_source_set_duration),
    JS_CGETSET_DEF("sourceBuffers", js_media_source_get_source_buffers, NULL),
    JS_CGETSET_DEF("activeSourceBuffers", js_media_source_get_active_source_buffers, NULL),
};
const size_t js_media_source_proto_funcs_count = sizeof(js_media_source_proto_funcs) / sizeof(js_media_source_proto_funcs[0]);

// ============================================================================
// SourceBuffer
// ============================================================================

/* Start an update (appendBuffer / remove): updating until its events fire. */
static bool sb_begin_update(JSContextHandle ctx, GCValue this_val, SourceBufferDataHandle sb) {
    if (SAFE_GET_OR(sb, SourceBufferDataHandle, updating, 0)) {
        throw_dom_exception(ctx, "InvalidStateError", "This SourceBuffer is still processing an 'appendBuffer' or 'remove' operation.");
        return false;
    }
    SAFE_SET(sb, SourceBufferDataHandle, updating, 1);
    media_queue_event(this_val, "updatestart", false);
    return true;
}

static void sb_end_update(GCValue this_val) {
    media_queue_event(this_val, "update", true);
    media_queue_event(this_val, "updateend", false);
}

// SourceBuffer.prototype.appendBuffer
GCValue js_source_buffer_append_buffer(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    SourceBufferDataHandle sb = JS_GetOpaqueHandle2(ctx, this_val, js_source_buffer_class_id);
    if (SAFE_IS_NULL(sb)) return JS_ThrowTypeError(ctx, "Invalid SourceBuffer");
    if (argc < 1) return JS_ThrowTypeError(ctx, "requires at least 1 argument(s)");

    /* ArrayBuffer, or a view on one (TypedArray / DataView). */
    size_t size = 0;
    const uint8_t *data = JS_GetArrayBuffer(ctx, &size, argv[0]);
    /* (not an ArrayBuffer: JS_GetArrayBuffer left a TypeError pending, which a view is not -- dropped, or it came out of
     * a later call: YouTube's player saw "ArrayBuffer object expected" thrown by appendBuffer of a Uint8Array, and
     * stopped) */
    if (!data && JS_HasException(ctx)) JS_GetException(ctx);
    if (!data && JS_IsObject(argv[0])) {
        GCValue buf = JS_GetPropertyStr(ctx, argv[0], "buffer");
        size_t whole = 0;
        const uint8_t *base = JS_IsObject(buf) ? JS_GetArrayBuffer(ctx, &whole, buf) : NULL;
        if (base) {
            int64_t off = 0, len = 0;
            JS_ToInt64(ctx, &off, JS_GetPropertyStr(ctx, argv[0], "byteOffset"));
            JS_ToInt64(ctx, &len, JS_GetPropertyStr(ctx, argv[0], "byteLength"));
            if (off >= 0 && len >= 0 && (uint64_t)(off + len) <= whole) {
                data = base + off;
                size = (size_t)len;
            }
        }
    }
    if (!data) return JS_ThrowTypeError(ctx, "appendBuffer: not an ArrayBuffer or view");
    if (sb_removed(ctx, this_val))
        return throw_dom_exception(ctx, "InvalidStateError", "Failed to execute 'appendBuffer' on 'SourceBuffer': This SourceBuffer has been removed from the parent media source.");
    if (!SAFE_GET_OR(sb, SourceBufferDataHandle, updating, 0)) ms_reopen(ctx, this_val);
    if (!sb_begin_update(ctx, this_val, sb)) return JS_EXCEPTION;

    SourceBufferData *d = (SourceBufferData *)gc_deref(sb);
    if (d && d->mb && !media_buffer_append(d->mb, data, size, d->timestamp_offset))
        media_queue_event(this_val, "error", false);
    d = (SourceBufferData *)gc_deref(sb);
    if (media_log_on() && d) {
        MediaRange r[MAX_RANGES];
        int n = media_buffer_ranges(d->mb, r, MAX_RANGES);
        MEDIA_LOG("append %zu bytes to %.60s: init=%d ranges=%d [%.3f, %.3f]", size, d->mime_type,
                  media_buffer_has_init(d->mb), n, n ? r[0].start : 0.0, n ? r[n - 1].end : 0.0);
    }
    /* A newly complete initialization segment declares the duration. */
    GCValue ms_obj = JS_GetPropertyStr(ctx, this_val, "__mediaSource");
    MediaSourceDataHandle ms = JS_IsObject(ms_obj) ? JS_GetOpaqueHandle(ms_obj, js_media_source_class_id) : GC_HANDLE_NULL;
    d = (SourceBufferData *)gc_deref(sb);
    if (!SAFE_IS_NULL(ms) && d && d->mb && isnan(SAFE_GET_OR(ms, MediaSourceDataHandle, duration, NAN))) {
        double dur = media_buffer_duration(d->mb);
        if (dur > 0.0) SAFE_SET(ms, MediaSourceDataHandle, duration, dur);
    }
    sb_end_update(this_val);
    return JS_UNDEFINED;
}

// SourceBuffer.prototype.abort
GCValue js_source_buffer_abort(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    SourceBufferDataHandle sb = JS_GetOpaqueHandle2(ctx, this_val, js_source_buffer_class_id);
    if (SAFE_IS_NULL(sb)) return JS_ThrowTypeError(ctx, "Invalid SourceBuffer");
    if (sb_removed(ctx, this_val))
        return throw_dom_exception(ctx, "InvalidStateError", "Failed to execute 'abort' on 'SourceBuffer': This SourceBuffer has been removed from the parent media source.");
    if (ms_state(JS_GetPropertyStr(ctx, this_val, "__mediaSource")) != 1)
        return throw_dom_exception(ctx, "InvalidStateError", "Failed to execute 'abort' on 'SourceBuffer': The parent media source's readyState is not 'open'.");
    sb_abort_update(this_val);
    SourceBufferData *d = (SourceBufferData *)gc_deref(sb);
    if (d && d->mb) media_buffer_reset_parser(d->mb);
    return JS_UNDEFINED;
}

// SourceBuffer.prototype.changeType
GCValue js_source_buffer_change_type(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (argc < 1) return JS_ThrowTypeError(ctx, "requires at least 1 argument(s)");
    SourceBufferDataHandle sb = JS_GetOpaqueHandle2(ctx, this_val, js_source_buffer_class_id);
    if (SAFE_IS_NULL(sb)) return JS_ThrowTypeError(ctx, "Invalid SourceBuffer");
    const char *mime_type = JS_ToCString(ctx, argv[0]);
    MEDIA_LOG("changeType(%s) supported=%d", mime_type ? mime_type : "", media_type_supported(mime_type));
    if (!mime_type || !media_type_supported(mime_type))
        return JS_ThrowTypeError(ctx, "NotSupportedError: unsupported type");
    SAFE_SET_STR(sb, SourceBufferDataHandle, mime_type, mime_type);
    /* The next initialization segment describes the new codec. */
    SourceBufferData *d = (SourceBufferData *)gc_deref(sb);
    if (d) {
        if (d->mb) media_buffer_destroy(d->mb);
        d->mb = media_buffer_create(mime_type);
    }
    return JS_UNDEFINED;
}

// SourceBuffer.prototype.remove
GCValue js_source_buffer_remove(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    SourceBufferDataHandle sb = JS_GetOpaqueHandle2(ctx, this_val, js_source_buffer_class_id);
    if (SAFE_IS_NULL(sb)) return JS_ThrowTypeError(ctx, "Invalid SourceBuffer");
    double start = 0.0, end = 0.0;
    if (argc < 2) return JS_ThrowTypeError(ctx, "Failed to execute 'remove' on 'SourceBuffer': 2 arguments required, but only %d present.", argc);
    if (JS_ToFloat64(ctx, &start, argv[0])) return JS_EXCEPTION;
    if (!isfinite(start)) return JS_ThrowTypeError(ctx, "Failed to execute 'remove' on 'SourceBuffer': The provided double value is non-finite.");
    if (JS_ToFloat64(ctx, &end, argv[1])) return JS_EXCEPTION;
    if (sb_removed(ctx, this_val))
        return throw_dom_exception(ctx, "InvalidStateError", "Failed to execute 'remove' on 'SourceBuffer': This SourceBuffer has been removed from the parent media source.");
    if (SAFE_GET_OR(sb, SourceBufferDataHandle, updating, 0))
        return throw_dom_exception(ctx, "InvalidStateError", "Failed to execute 'remove' on 'SourceBuffer': This SourceBuffer is still processing an 'appendBuffer' or 'remove' operation.");
    {
        GCValue ms_obj = JS_GetPropertyStr(ctx, this_val, "__mediaSource");
        MediaSourceDataHandle ms = JS_GetOpaqueHandle(ms_obj, js_media_source_class_id);
        double dur = SAFE_IS_NULL(ms) ? NAN : SAFE_GET_OR(ms, MediaSourceDataHandle, duration, NAN);
        /* (a duration not known here, its init segment not parsed: no limit) */
        if (isnan(dur)) dur = INFINITY;
        if (start < 0 || start > dur) return JS_ThrowTypeError(ctx, "Failed to execute 'remove' on 'SourceBuffer': The start provided is outside the range.");
        if (!(end > start)) return JS_ThrowTypeError(ctx, "Failed to execute 'remove' on 'SourceBuffer': The end value provided must be greater than the start.");
    }
    ms_reopen(ctx, this_val);
    if (!sb_begin_update(ctx, this_val, sb)) return JS_EXCEPTION;
    SourceBufferData *d = (SourceBufferData *)gc_deref(sb);
    if (d && d->mb) media_buffer_remove(d->mb, start, end);
    sb_end_update(this_val);
    return JS_UNDEFINED;
}

// SourceBuffer.updating getter
GCValue js_source_buffer_get_updating(JSContextHandle ctx, GCValue this_val) {
    SourceBufferDataHandle sb = JS_GetOpaqueHandle2(ctx, this_val, js_source_buffer_class_id);
    if (SAFE_IS_NULL(sb)) return JS_ThrowTypeError(ctx, "Invalid SourceBuffer");
    return JS_NewBool(ctx, SAFE_GET_OR(sb, SourceBufferDataHandle, updating, 0));
}

// SourceBuffer.buffered getter
GCValue js_source_buffer_get_buffered(JSContextHandle ctx, GCValue this_val) {
    MediaRange r[MAX_RANGES];
    int n = media_buffer_ranges(sb_media(this_val), r, MAX_RANGES);
    return make_time_ranges(ctx, r, n);
}

// SourceBuffer.timestampOffset getter/setter
GCValue js_source_buffer_get_timestamp_offset(JSContextHandle ctx, GCValue this_val) {
    SourceBufferDataHandle sb = JS_GetOpaqueHandle2(ctx, this_val, js_source_buffer_class_id);
    if (SAFE_IS_NULL(sb)) return JS_ThrowTypeError(ctx, "Invalid SourceBuffer");
    return JS_NewFloat64(ctx, SAFE_GET_OR(sb, SourceBufferDataHandle, timestamp_offset, 0.0));
}

GCValue js_source_buffer_set_timestamp_offset(JSContextHandle ctx, GCValue this_val, GCValue val) {
    SourceBufferDataHandle sb = JS_GetOpaqueHandle2(ctx, this_val, js_source_buffer_class_id);
    if (SAFE_IS_NULL(sb)) return JS_ThrowTypeError(ctx, "Invalid SourceBuffer");
    double offset;
    if (JS_ToFloat64(ctx, &offset, val)) return JS_EXCEPTION;
    if (!isfinite(offset)) return JS_ThrowTypeError(ctx, "Failed to set the 'timestampOffset' property on 'SourceBuffer': The provided double value is non-finite.");
    if (sb_removed(ctx, this_val))
        return throw_dom_exception(ctx, "InvalidStateError", "Failed to set the 'timestampOffset' property on 'SourceBuffer': This SourceBuffer has been removed from the parent media source.");
    if (SAFE_GET_OR(sb, SourceBufferDataHandle, updating, 0))
        return throw_dom_exception(ctx, "InvalidStateError", "Failed to set the 'timestampOffset' property on 'SourceBuffer': This SourceBuffer is still processing an 'appendBuffer' or 'remove' operation.");
    ms_reopen(ctx, this_val);
    SAFE_SET(sb, SourceBufferDataHandle, timestamp_offset, offset);
    return JS_UNDEFINED;
}

// SourceBuffer.mode getter/setter
GCValue js_source_buffer_get_mode(JSContextHandle ctx, GCValue this_val) {
    SourceBufferDataHandle sb = JS_GetOpaqueHandle2(ctx, this_val, js_source_buffer_class_id);
    if (SAFE_IS_NULL(sb)) return JS_ThrowTypeError(ctx, "Invalid SourceBuffer");
    return JS_NewString(ctx, SAFE_GET_OR(sb, SourceBufferDataHandle, mode, "segments"));
}

GCValue js_source_buffer_set_mode(JSContextHandle ctx, GCValue this_val, GCValue val) {
    SourceBufferDataHandle sb = JS_GetOpaqueHandle2(ctx, this_val, js_source_buffer_class_id);
    if (SAFE_IS_NULL(sb)) return JS_ThrowTypeError(ctx, "Invalid SourceBuffer");
    const char *mode = JS_ToCString(ctx, val);
    if (!mode) return JS_EXCEPTION;
    /* (an enumeration's: another value ignored) */
    if (strcmp(mode, "segments") && strcmp(mode, "sequence")) { JS_FreeCString(ctx, mode); return JS_UNDEFINED; }
    if (sb_removed(ctx, this_val))
        return throw_dom_exception(ctx, "InvalidStateError", "Failed to set the 'mode' property on 'SourceBuffer': This SourceBuffer has been removed from the parent media source.");
    if (SAFE_GET_OR(sb, SourceBufferDataHandle, updating, 0))
        return throw_dom_exception(ctx, "InvalidStateError", "Failed to set the 'mode' property on 'SourceBuffer': This SourceBuffer is still processing an 'appendBuffer' or 'remove' operation.");
    ms_reopen(ctx, this_val);
    SAFE_SET_STR(sb, SourceBufferDataHandle, mode, mode);
    return JS_UNDEFINED;
}

const JSCFunctionListEntry js_source_buffer_proto_funcs[] = {
    JS_CFUNC_DEF("appendBuffer", 1, js_source_buffer_append_buffer),
    JS_CFUNC_DEF("abort", 0, js_source_buffer_abort),
    JS_CFUNC_DEF("changeType", 1, js_source_buffer_change_type),
    JS_CFUNC_DEF("remove", 2, js_source_buffer_remove),
    JS_CGETSET_DEF("updating", js_source_buffer_get_updating, NULL),
    JS_CGETSET_DEF("buffered", js_source_buffer_get_buffered, NULL),
    JS_CGETSET_DEF("timestampOffset", js_source_buffer_get_timestamp_offset, js_source_buffer_set_timestamp_offset),
    JS_CGETSET_DEF("mode", js_source_buffer_get_mode, js_source_buffer_set_mode),
    JS_PROP_DOUBLE_DEF("appendWindowStart", 0, JS_PROP_WRITABLE),
    JS_PROP_DOUBLE_DEF("appendWindowEnd", INFINITY, JS_PROP_WRITABLE),
};
const size_t js_source_buffer_proto_funcs_count = sizeof(js_source_buffer_proto_funcs) / sizeof(js_source_buffer_proto_funcs[0]);

void js_media_make_event_target(JSContextHandle ctx, GCValue obj) {
    GCValue ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "EventTarget");
    GCValue proto = JS_IsObject(ctor) ? JS_GetPropertyStr(ctx, ctor, "prototype") : JS_UNDEFINED;
    if (!JS_IsObject(proto)) return;
    static const char *const names[] = { "addEventListener", "removeEventListener", "dispatchEvent" };
    for (int i = 0; i < 3; i++) {
        GCValue fn = JS_GetPropertyStr(ctx, proto, names[i]);
        if (JS_IsFunction(ctx, fn)) JS_SetPropertyStr(ctx, obj, names[i], fn);
    }
}

// ============================================================================
// Media element playback
// ============================================================================

enum { HAVE_NOTHING, HAVE_METADATA, HAVE_CURRENT_DATA, HAVE_FUTURE_DATA, HAVE_ENOUGH_DATA };
enum { NET_EMPTY, NET_IDLE, NET_LOADING, NET_NO_SOURCE };

/* No data for this long and a load is stalled (HTML: "about three seconds";
 * it only tells the page, and a test's clock is short). */
#define MEDIA_STALL_MS 1000

typedef struct MediaPlayer {
    GCValue video, ms;          /* rooted while attached */
    NodeId node;
    bool paused, waiting, seeking, ended;
    bool poster_off;            /* (the show-poster flag unset: played or seeked since its load) */
    double t;                   /* current time at base_ms */
    unsigned long long base_ms;
    double rate;
    int ready;
    bool sent_metadata, sent_loadeddata;
    unsigned long long last_timeupdate_ms;
    unsigned long long last_paint_ms;
    uint64_t shown_frame;       /* the frame media_refresh_video_frames last put */
    const void *frame_mb;       /* (the buffer a frame was last taken from for the page: media_video_last_frame_current) */
    int shown_w, shown_h;
    int seek_wait;              /* turns before a seek may finish */
    /* A plain resource (no MediaSource): */
    bool plain;
    MediaBuffer *mb;            /* the demuxed file, once it has all arrived */
    int net;                    /* networkState */
    bool select_pending;        /* resource selection, at the next turn */
    bool fetching, complete, defer_fetch;
    bool load_called;   /* (a script called load(): preload=none no longer holds the fetch back, as in Chrome;
                         *  apple.com's videos load() then wait for canplay before they play()) */
    bool lazy_wait;             /* (loading=lazy: its fetch held until its document has loaded) */
    bool can_autoplay;
    bool stalled, stalled_sent;
    uintptr_t load_id;          /* the current fetch's: a stale one is ignored */
    unsigned long long fetch_ms;
    /* (when a plain resource's bytes came, page_time_ms: what it makes ready waits for the timers already due then,
     * HTML's readyState changes being tasks queued behind them.  Amazon's hero videos: Video.js's 1 ms ready timer ran
     * after a video that loaded while it waited was already ready to play, and its play() was lost) */
    unsigned long long data_at;
    double default_start;       /* a seek before there was anything to seek in */
    int error;                  /* MediaError code, 0 = none */
    int source_next;            /* the <source> child to try next */
    char *url;                  /* currentSrc */
    GCValue waiters;            /* rooted: pending play() [resolve, reject, ...] */
} MediaPlayer;

/* Someone shows new frames without a layout (media_refresh_video_frames):
 * a playing video then asks for no layouts of its own. */
static bool g_refreshing;

#define MAX_PLAYERS 256
static MediaPlayer *g_players[MAX_PLAYERS];
static int g_nplayers;
static JSContextHandle g_media_ctx;   /* the context players were attached in */

/* A new document in this process (page_engine_reset, the JS heap gone with
 * the last one's): no players, no queued events. */
void media_api_reset(void) {
    for (int i = 0; i < g_nplayers; i++) {
        media_buffer_destroy(g_players[i]->mb);
        free(g_players[i]->url);
        free(g_players[i]);
    }
    g_nplayers = 0;
    g_ntasks = 0;
    dom_media_forget();
    g_media_ctx = GC_HANDLE_NULL;
    g_refreshing = false;
}

static MediaPlayer *player_of(GCValue video) {
    if (!JS_IsObject(video)) return NULL;
    for (int i = 0; i < g_nplayers; i++)
        if (JS_VALUE_GET_HANDLE(g_players[i]->video) == JS_VALUE_GET_HANDLE(video)) return g_players[i];
    return NULL;
}

/* The media time at page time now_ms. */
static double player_time_at(const MediaPlayer *p, unsigned long long now_ms) {
    if (p->paused || p->waiting || p->seeking || p->ready < HAVE_FUTURE_DATA) return p->t;
    return p->t + (double)(now_ms - p->base_ms) / 1000.0 * p->rate;
}

static double player_time(const MediaPlayer *p) {
    if (p->paused || p->waiting || p->seeking || p->ready < HAVE_FUTURE_DATA) return p->t;
    return player_time_at(p, (unsigned long long)page_clock_now_ms());
}

static void player_settle_clock(MediaPlayer *p) {
    p->t = player_time(p);
    p->base_ms = (unsigned long long)page_clock_now_ms();
}

static int player_ranges(JSContextHandle ctx, MediaPlayer *p, MediaRange *out, int max);

static double player_duration(MediaPlayer *p) {
    if (p->plain) {
        if (!media_buffer_has_init(p->mb)) return NAN;
        double d = media_buffer_duration(p->mb);
        if (d > 0.0) return d;
        /* (a file that does not say: where its samples end) */
        MediaRange r[MAX_RANGES];
        int n = media_buffer_ranges(p->mb, r, MAX_RANGES);
        return n > 0 ? r[n - 1].end : NAN;
    }
    MediaSourceDataHandle ms = JS_GetOpaqueHandle(p->ms, js_media_source_class_id);
    if (SAFE_IS_NULL(ms) || SAFE_GET_OR(ms, MediaSourceDataHandle, ready_state, 0) == 0) return NAN;
    return SAFE_GET_OR(ms, MediaSourceDataHandle, duration, NAN);
}

/* The active SourceBuffers' media. */
static int player_buffers(JSContextHandle ctx, MediaPlayer *p, MediaBuffer **out, int max) {
    if (p->plain) {
        if (!p->mb || max < 1) return 0;
        out[0] = p->mb;
        return 1;
    }
    GCValue arr = JS_GetPropertyStr(ctx, p->ms, "__activeSourceBuffers");
    int32_t len = 0;
    JS_ToInt32(ctx, &len, JS_GetPropertyStr(ctx, arr, "length"));
    int n = 0;
    for (int32_t i = 0; i < len && n < max; i++) {
        MediaBuffer *mb = sb_media(JS_GetPropertyUint32(ctx, arr, (uint32_t)i));
        if (mb) out[n++] = mb;
    }
    return n;
}

/* Is [t, t + ahead) buffered in mb?  Starting up to `slack` early counts
 * (a stream whose first frame is a few ms after 0 still starts at 0). */
static bool covers(MediaBuffer *mb, double t, double ahead, double duration) {
    MediaRange r[MAX_RANGES];
    int n = media_buffer_ranges(mb, r, MAX_RANGES);
    const double slack = 0.3;
    for (int i = 0; i < n; i++) {
        if (t < r[i].start - slack || t >= r[i].end) continue;
        double need = t + ahead;
        if (!isnan(duration) && need > duration) need = duration;
        return r[i].end >= need - 0.05;
    }
    return false;
}

/* The buffered ranges of the element: the intersection of its SourceBuffers'. */
static int player_ranges(JSContextHandle ctx, MediaPlayer *p, MediaRange *out, int max) {
    MediaBuffer *mbs[8];
    int nb = player_buffers(ctx, p, mbs, 8);
    if (nb == 0) return 0;
    int n = media_buffer_ranges(mbs[0], out, max);
    for (int b = 1; b < nb; b++) {
        MediaRange other[MAX_RANGES], res[MAX_RANGES];
        int m = media_buffer_ranges(mbs[b], other, MAX_RANGES), k = 0;
        for (int i = 0; i < n; i++)
            for (int j = 0; j < m && k < MAX_RANGES; j++) {
                double s = fmax(out[i].start, other[j].start), e = fmin(out[i].end, other[j].end);
                if (e > s) res[k++] = (MediaRange){ s, e };
            }
        n = k < max ? k : max;
        memcpy(out, res, (size_t)n * sizeof(MediaRange));
    }
    return n;
}

static MediaBuffer *player_video_buffer(JSContextHandle ctx, MediaPlayer *p);

/* What selectors see of it: :playing, :seeking, :buffering, :stalled. */
static void player_sync_state(MediaPlayer *p) {
    if (!p->node || !dom_valid(p->node)) return;
    const uint16_t mask = DOM_ST_PLAYING | DOM_ST_SEEKING | DOM_ST_BUFFERING | DOM_ST_STALLED;
    uint16_t on = 0;
    if (!p->paused) on |= DOM_ST_PLAYING;
    if (p->seeking) on |= DOM_ST_SEEKING;
    if (!p->paused && (!p->plain || p->net == NET_LOADING) && p->ready <= HAVE_CURRENT_DATA) {
        on |= DOM_ST_BUFFERING;
        if (p->stalled) on |= DOM_ST_STALLED;
    }
    uint32_t s = dom_slot(p->node);
    uint16_t now = (uint16_t)((g_dom.state[s] & ~mask) | on);
    if (now == g_dom.state[s]) return;
    g_dom.state[s] = now;
    dom_mark_dirty(p->node, DOMF_DIRTY_ATTR);
    dom_request_layout();
}

/* The pending play() promises go with this event: settled after it fires. */
static void player_queue_settle(MediaPlayer *p, const char *type, int settle) {
    media_queue_event(p->video, type, false);
    MediaTask *t = &g_tasks[g_ntasks - 1];
    t->settle = settle;
    t->waiters = p->waiters;
    p->waiters = JS_UNDEFINED;
}

static void player_seek(MediaPlayer *p, double t) {
    if (t < 0) t = 0;
    p->t = t;
    p->base_ms = (unsigned long long)page_clock_now_ms();
    p->seeking = true;
    p->seek_wait = 1;           /* (it is seeking for the event, at least) */
    p->ended = false;
    media_queue_event(p->video, "seeking", false);
    player_sync_state(p);
}

static void player_fetch(MediaPlayer *p);
static void player_update(JSContextHandle ctx, MediaPlayer *p) {
    /* (a lazy one: fetched once its document's load event is past) */
    if (p->lazy_wait) {
        bool done = false;
        GCValue d = JS_GetPropertyStr(ctx, p->video, "ownerDocument");
        if (JS_IsObject(d)) {
            GCValue rs = JS_GetPropertyStr(ctx, d, "readyState");
            const char *r = JS_IsString(rs) ? JS_ToCString(ctx, rs) : NULL;
            done = r && !strcmp(r, "complete");
            if (r) JS_FreeCString(ctx, r);
        }
        if (done) { p->lazy_wait = false; if (p->defer_fetch) player_fetch(p); }
    }
    if (p->plain && p->data_at) {
        extern bool timer_due_by(unsigned long long t);
        if (timer_due_by(p->data_at)) return;
        p->data_at = 0;
    }
    if (p->plain && !p->mb) {
        /* (loading, or nothing to do) */
        if (p->fetching && !p->stalled_sent &&
            (unsigned long long)page_clock_now_ms() - p->fetch_ms >= MEDIA_STALL_MS) {
            p->stalled_sent = true;
            p->stalled = true;
            media_queue_event(p->video, "stalled", false);
        }
        player_sync_state(p);
        return;
    }
    MediaBuffer *mbs[8];
    int nb = player_buffers(ctx, p, mbs, 8);
    bool meta = nb > 0;
    for (int i = 0; i < nb; i++) if (!media_buffer_has_init(mbs[i])) meta = false;
    double duration = player_duration(p);
    double t = player_time(p);

    int ready = HAVE_NOTHING;
    if (meta) {
        bool cur = true, future = true;
        for (int i = 0; i < nb; i++) {
            if (!covers(mbs[i], t, 0.0, duration)) cur = false;
            if (!covers(mbs[i], t, 1.0, duration)) future = false;
        }
        ready = future ? HAVE_ENOUGH_DATA : cur ? HAVE_CURRENT_DATA : HAVE_METADATA;
        if (p->plain) ready = HAVE_ENOUGH_DATA;     /* (it has all of it) */
    }
    int old = p->ready;
    if (ready != old)
        MEDIA_LOG("readyState %d -> %d at t=%.3f (paused=%d, duration=%.3f)", old, ready, t, p->paused, duration);

    if (ready >= HAVE_METADATA && !p->sent_metadata) {
        p->sent_metadata = true;
        if (p->node) { dom_mark_dirty(p->node, DOMF_DIRTY_ATTR); dom_request_relayout(); }   /* (its natural size known now) */
        media_queue_event(p->video, "durationchange", false);
        media_queue_event(p->video, "loadedmetadata", false);
        media_queue_event(p->video, "resize", false);
        if (p->default_start > 0.0) {
            double at = p->default_start;
            p->default_start = 0.0;
            player_seek(p, !isnan(duration) && at > duration ? duration : at);
        }
    }
    if (ready < HAVE_FUTURE_DATA && old >= HAVE_FUTURE_DATA) {
        player_settle_clock(p);         /* freeze the clock while stalled */
        if (!p->paused) { p->waiting = true; media_queue_event(p->video, "waiting", false); }
    }
    p->ready = ready;
    if (ready >= HAVE_CURRENT_DATA && !p->sent_loadeddata) {
        p->sent_loadeddata = true;
        media_queue_event(p->video, "loadeddata", false);
    }
    if (p->seek_wait > 0) p->seek_wait--;
    else if (p->seeking && ready >= HAVE_CURRENT_DATA) {
        p->seeking = false;
        p->base_ms = (unsigned long long)page_clock_now_ms();
        media_queue_event(p->video, "seeked", false);
        media_queue_event(p->video, "timeupdate", false);
    }
    if (ready >= HAVE_FUTURE_DATA && old < HAVE_FUTURE_DATA) {
        p->base_ms = (unsigned long long)page_clock_now_ms();
        media_queue_event(p->video, "canplay", false);
        if (ready == HAVE_ENOUGH_DATA) media_queue_event(p->video, "canplaythrough", false);
        if (p->plain && p->paused && p->can_autoplay && dom_get_attr_str(p->node, "autoplay")) {
            p->can_autoplay = false;
            p->paused = false;
            p->poster_off = true;
            media_queue_event(p->video, "play", false);
        }
        if (!p->paused) {
            p->waiting = false;
            if (p->plain) player_queue_settle(p, "playing", SETTLE_RESOLVE);
            else media_queue_event(p->video, "playing", false);
        }
    }

    unsigned long long now = (unsigned long long)page_clock_now_ms();
    MediaSourceDataHandle ms = p->plain ? GC_HANDLE_NULL : JS_GetOpaqueHandle(p->ms, js_media_source_class_id);
    bool stream_ended = p->plain ? p->complete : !SAFE_IS_NULL(ms) && SAFE_GET_OR(ms, MediaSourceDataHandle, ready_state, 0) == 2;
    if (!p->paused && !p->ended && !p->seeking && stream_ended && !isnan(duration) && player_time(p) >= duration - 0.05) {
        if (p->plain && dom_get_attr_str(p->node, "loop")) {
            player_seek(p, 0.0);
        } else {
            p->t = duration;
            p->base_ms = now;
            p->paused = true;
            p->ended = true;
            media_queue_event(p->video, "timeupdate", false);
            media_queue_event(p->video, "pause", false);
            if (p->plain) player_queue_settle(p, "ended", SETTLE_ABORT);
            else media_queue_event(p->video, "ended", false);
        }
    }
    bool running = !p->paused && !p->waiting && p->ready >= HAVE_FUTURE_DATA;
    if (running && now - p->last_timeupdate_ms >= 250) {
        p->last_timeupdate_ms = now;
        media_queue_event(p->video, "timeupdate", false);
    }
    /* Decode the frame the next paint will ask for while the page runs
     * (at the time already read: each read moves CYBER_DET_TIME's clock). */
    if (p->ready >= HAVE_CURRENT_DATA) {
        MediaBuffer *vmb = player_video_buffer(ctx, p);
        if (vmb) media_buffer_prefetch(vmb, player_time_at(p, now));
    }
    /* A new frame needs a repaint (but is not a document change: the
     * page can still be quiet while a video plays).  With frames refreshed
     * in place (media_refresh_video_frames), only a new state needs a
     * layout. */
    if (p->ready != old || (running && !g_refreshing && now - p->last_paint_ms >= 500)) {
        p->last_paint_ms = now;
        g_dom_needs_layout = 1;
    }
    player_sync_state(p);
}

/* ---- a plain resource: the load algorithm ---- */

static MediaPlayer *player_ensure(JSContextHandle ctx, GCValue video) {
    MediaPlayer *p = player_of(video);
    if (p || !JS_IsObject(video) || g_nplayers == MAX_PLAYERS) return p;
    p = (MediaPlayer *)calloc(1, sizeof(MediaPlayer));
    if (!p) return NULL;
    p->plain = true;
    p->video = video;
    p->ms = JS_UNDEFINED;
    p->waiters = JS_UNDEFINED;
    root_value(video, true);
    p->node = dom_node_of(video);
    g_media_ctx = ctx;
    p->paused = true;
    p->rate = 1.0;
    p->can_autoplay = true;
    p->base_ms = (unsigned long long)page_clock_now_ms();
    g_players[g_nplayers++] = p;
    return p;
}

static void player_select(JSContextHandle ctx, MediaPlayer *p);

/* Nothing (more) can be played. */
static void player_load_failed(MediaPlayer *p) {
    p->fetching = false;
    p->stalled = false;
    p->error = 4;       /* MEDIA_ERR_SRC_NOT_SUPPORTED */
    p->net = NET_NO_SOURCE;
    player_queue_settle(p, "error", SETTLE_UNSUPPORTED);
    player_sync_state(p);
}

/* This resource can't be played: the next <source>, or that's all. */
static void player_try_next(JSContextHandle ctx, MediaPlayer *p) {
    if (p->node && dom_get_attr_str(p->node, "src")) { player_load_failed(p); return; }
    int i = 0;
    for (NodeId c = dom_first_child(p->node); c; c = dom_next_sibling(c))
        if (dom_kind(c) == DOM_K_ELEMENT && !strcmp(dom_local_name(c), "source") && ++i == p->source_next) {
            media_queue_event(dom_js(ctx, c), "error", false);
            break;
        }
    player_select(ctx, p);
}

/* (an MP3, FLAC or Ogg file, sniffed by its bytes: its duration from its headers, for a silent stand-in the engine can
 * play (no decoder of its own for these); 0 when it is none of them) */
static double media_sniff_audio_duration(const uint8_t *d, size_t n) {
    if (n >= 4 && !memcmp(d, "fLaC", 4) && n >= 4 + 4 + 18) {
        const uint8_t *si = d + 8;     /* (STREAMINFO, the first metadata block) */
        uint32_t rate = ((uint32_t)si[10] << 12) | ((uint32_t)si[11] << 4) | (si[12] >> 4);
        uint64_t total = ((uint64_t)(si[13] & 0x0F) << 32) | ((uint64_t)si[14] << 24) | ((uint64_t)si[15] << 16) | ((uint64_t)si[16] << 8) | si[17];
        return rate ? (double)total / rate : 0;
    }
    if (n >= 28 && !memcmp(d, "OggS", 4)) {
        uint32_t rate = 0;
        for (size_t i = 0; i + 16 < n && i < 512 && !rate; i++) {
            if (!memcmp(d + i, "OpusHead", 8)) rate = 48000;
            else if (d[i] == 1 && !memcmp(d + i + 1, "vorbis", 6) && i + 16 < n) rate = (uint32_t)d[i + 12] | ((uint32_t)d[i + 13] << 8) | ((uint32_t)d[i + 14] << 16) | ((uint32_t)d[i + 15] << 24);
        }
        uint64_t gran = 0;
        for (size_t i = n >= 28 ? n - 28 : 0; ; i--) {
            if (!memcmp(d + i, "OggS", 4)) { for (int k = 7; k >= 0; k--) gran = (gran << 8) | d[i + 6 + k]; break; }
            if (i == 0) break;
        }
        return rate && gran ? (double)gran / rate : (rate ? 1.0 : 0);
    }
    size_t off = 0;
    if (n >= 10 && !memcmp(d, "ID3", 3)) off = 10 + (((size_t)(d[6] & 0x7F) << 21) | ((size_t)(d[7] & 0x7F) << 14) | ((size_t)(d[8] & 0x7F) << 7) | (d[9] & 0x7F));
    for (size_t i = off; i + 4 <= n && i < off + 4096; i++) {
        if (d[i] != 0xFF || (d[i + 1] & 0xE0) != 0xE0) continue;
        int ver = (d[i + 1] >> 3) & 3, layer = (d[i + 1] >> 1) & 3, bi = d[i + 2] >> 4, ri = (d[i + 2] >> 2) & 3;
        if (layer != 1 || bi == 0 || bi == 15 || ri == 3 || ver == 1) continue;     /* (Layer III frames only) */
        static const int br1[] = { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320 };
        static const int br2[] = { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160 };
        int kbps = ver == 3 ? br1[bi] : br2[bi];
        return kbps ? (double)(n - i) * 8.0 / (kbps * 1000.0) : 0;
    }
    return 0;
}
/* (a WAV of silence that long, 8 kHz 16-bit mono; malloc'd) */
static uint8_t *media_silent_wav(double seconds, size_t *out_n) {
    if (!(seconds > 0)) seconds = 0.1;
    if (seconds > 600) seconds = 600;
    uint32_t frames = (uint32_t)(seconds * 8000.0 + 0.5), data = frames * 2;
    uint8_t *w = calloc(1, 44 + (size_t)data);
    if (!w) return NULL;
    uint32_t v;
    memcpy(w, "RIFF", 4); v = 36 + data; memcpy(w + 4, &v, 4); memcpy(w + 8, "WAVEfmt ", 8);
    v = 16; memcpy(w + 16, &v, 4);
    uint16_t h = 1; memcpy(w + 20, &h, 2); h = 1; memcpy(w + 22, &h, 2);
    v = 8000; memcpy(w + 24, &v, 4); v = 16000; memcpy(w + 28, &v, 4);
    h = 2; memcpy(w + 32, &h, 2); h = 16; memcpy(w + 34, &h, 2);
    memcpy(w + 36, "data", 4); memcpy(w + 40, &data, 4);
    *out_n = 44 + (size_t)data;
    return w;
}

static void media_fetch_done(JSContextHandle ctx, void *user, const char *url, bool ok, int status,
                             PlatformHttpBuffer *resp, const char *err) {
    (void)url;
    MediaPlayer *p = NULL;
    for (int i = 0; i < g_nplayers && !p; i++)
        if (g_players[i]->plain && g_players[i]->fetching && g_players[i]->load_id == (uintptr_t)user) p = g_players[i];
    if (!p) return;     /* (it has moved on) */
    MEDIA_LOG("fetched %s: status %d, %zu bytes %s", p->url, status, resp ? resp->size : 0, err ? err : "");
    { extern double page_load_trace_clock(void); if (page_load_trace_clock() > 0.0) fprintf(stderr, "[load-trace] %.1f media fetched: %zu bytes %.100s\n", page_load_trace_clock(), resp ? resp->size : 0, p->url ? p->url : "-"); }
    p->fetching = false;
    p->stalled = false;
    const uint8_t *d = ok && status >= 200 && status < 300 && resp ? (const uint8_t *)resp->data : NULL;
    size_t n = d ? resp->size : 0;
    /* (by its bytes, as HTML sniffs: a server's type says little) */
    bool webm = n >= 4 && d[0] == 0x1A && d[1] == 0x45 && d[2] == 0xDF && d[3] == 0xA3;
    bool mp4 = n >= 8 && !memcmp(d + 4, "ftyp", 4);
    if (webm || mp4) {
        p->mb = media_buffer_create(webm ? "video/webm" : "video/mp4");
        if (p->mb && !media_buffer_load_whole(p->mb, d, n)) {
            media_buffer_destroy(p->mb);
            p->mb = NULL;
        }
    }
    if (!p->mb && n >= 12 && !memcmp(d, "RIFF", 4) && !memcmp(d + 8, "WAVE", 4)) {
        p->mb = media_buffer_create("audio/wav");
        if (p->mb && !media_buffer_load_wav(p->mb, d, n)) { media_buffer_destroy(p->mb); p->mb = NULL; }
    }
    if (!p->mb && d) {
        double dur = media_sniff_audio_duration(d, n);
        size_t wn = 0;
        uint8_t *w = dur > 0 ? media_silent_wav(dur, &wn) : NULL;
        if (w) {
            p->mb = media_buffer_create("audio/wav");
            if (p->mb && !media_buffer_load_wav(p->mb, w, wn)) { media_buffer_destroy(p->mb); p->mb = NULL; }
            free(w);
        }
    }
    if (!p->mb) { player_try_next(ctx, p); return; }
    p->complete = true;
    p->net = NET_IDLE;
    p->data_at = page_time_ms();
    if (!p->data_at) p->data_at = 1;
    media_queue_event(p->video, "progress", false);
    media_queue_event(p->video, "suspend", false);
}

static void player_fetch(MediaPlayer *p) {
    static uintptr_t next_id;
    p->defer_fetch = false;
    p->load_id = ++next_id;
    p->fetching = true;
    p->net = NET_LOADING;
    p->fetch_ms = (unsigned long long)page_clock_now_ms();
    { extern double page_load_trace_clock(void); if (page_load_trace_clock() > 0.0) fprintf(stderr, "[load-trace] %.1f media fetch: %.100s\n", page_load_trace_clock(), p->url ? p->url : "-"); }
    p->stalled = p->stalled_sent = false;
    /* (its destination, audio or video: Fetch Metadata, Mixed Content's upgrade) */
    {
        extern void dom_note_request(JSContextHandle ctx, GCValue el, const char *url, const char *dest);
        const char *ln_ = p->node ? dom_local_name(p->node) : NULL;
        bool cors_ = p->node && dom_get_attr_str(p->node, "crossorigin");
        if (SAFE_VALID(g_media_ctx) && p->url) dom_note_request(g_media_ctx, p->video, p->url, ln_ && !strcmp(ln_, "audio") ? (cors_ ? "audio:cors" : "audio") : (cors_ ? "video:cors" : "video"));
    }
    if (!js_quickjs_net_get_background(p->url, media_fetch_done, (void *)p->load_id)) player_load_failed(p);
}

/* Resource selection: the src attribute, or each <source> in turn. */
static void player_select(JSContextHandle ctx, MediaPlayer *p) {
    p->select_pending = false;
    const char *chosen = NULL;
    bool from_attr = false;
    if (p->node && (chosen = dom_get_attr_str(p->node, "src"))) from_attr = true;
    else if (p->node) {
        int i = 0;
        for (NodeId c = dom_first_child(p->node); c && !chosen; c = dom_next_sibling(c)) {
            if (dom_kind(c) != DOM_K_ELEMENT || strcmp(dom_local_name(c), "source")) continue;
            if (++i <= p->source_next) continue;
            p->source_next = i;
            const char *src = dom_get_attr_str(c, "src"), *type = dom_get_attr_str(c, "type");
            if (src && src[0] && (!type || !type[0] || media_type_supported(type))) chosen = src;
            else media_queue_event(dom_js(ctx, c), "error", false);
        }
        if (!chosen) {
            /* (none at all, or a new <source> may come) */
            p->net = i ? NET_NO_SOURCE : NET_EMPTY;
            player_sync_state(p);
            return;
        }
    } else {
        p->net = NET_EMPTY;
        return;
    }
    media_queue_event(p->video, "loadstart", false);
    p->net = NET_LOADING;
    if (from_attr && !chosen[0]) { player_load_failed(p); return; }
    free(p->url);
    p->url = dom_resolve_document_url(ctx, chosen);
    if (!p->url) { player_load_failed(p); return; }
    const char *preload = dom_get_attr_str(p->node, "preload");
    if (preload && !strcasecmp(preload, "none") && !dom_get_attr_str(p->node, "autoplay") && !p->load_called) {
        /* (until something asks to play it) */
        p->defer_fetch = true;
        p->net = NET_IDLE;
        media_queue_event(p->video, "suspend", false);
        return;
    }
    /* (loading=lazy: not before the load event, which it doesn't delay) */
    const char *lz = dom_get_attr_str(p->node, "loading");
    if (lz && !strcasecmp(lz, "lazy") && !dom_get_attr_str(p->node, "autoplay")) {
        p->defer_fetch = true;
        p->lazy_wait = true;
        p->net = NET_IDLE;
        return;
    }
    player_fetch(p);
}

void media_element_load(JSContextHandle ctx, GCValue video) {
    MEDIA_LOG("load()");
    MediaPlayer *p = player_ensure(ctx, video);
    /* (a MediaSource drives its own load: sourceopen, loadedmetadata, ...) */
    if (!p || !p->plain) return;
    if (p->net == NET_LOADING || p->net == NET_IDLE) media_queue_event(video, "abort", false);
    if (p->net != NET_EMPTY) media_queue_event(video, "emptied", false);
    if (p->t != 0.0) media_queue_event(video, "timeupdate", false);
    player_queue_settle(p, "", SETTLE_ABORT);
    p->fetching = p->complete = p->defer_fetch = false;
    p->data_at = 0;
    p->lazy_wait = false;
    p->load_id = 0;
    p->paused = true;
    p->waiting = p->seeking = p->ended = false;
    p->stalled = p->stalled_sent = false;
    p->seek_wait = 0;
    p->t = p->default_start = 0.0;
    p->poster_off = false;
    p->rate = 1.0;
    p->ready = HAVE_NOTHING;
    p->sent_metadata = p->sent_loadeddata = false;
    p->can_autoplay = true;
    p->error = 0;
    p->source_next = 0;
    p->shown_frame = 0;
    p->frame_mb = NULL;
    p->shown_w = p->shown_h = 0;
    free(p->url);
    p->url = NULL;
    media_buffer_destroy(p->mb);
    p->mb = NULL;
    p->base_ms = (unsigned long long)page_clock_now_ms();
    p->net = NET_NO_SOURCE;
    p->select_pending = true;
    player_sync_state(p);
    g_dom_needs_layout = 1;
}

/* load() as a script calls it */
void media_element_load_called(JSContextHandle ctx, GCValue video) {
    /* (a MediaSource attached: the load algorithm all the same -- abort and emptied, the MediaSource detached
     * (sourceclose), the playback position 0, paused, HAVE_NOTHING; then the resource selection with the src
     * as it is: the same MediaSource again only while its URL is still registered.  YouTube's next video calls
     * load() from stopVideo and builds the next video's first request from getCurrentTime(): with the old
     * position still running (5.3 s), the server sent the video from its 3 s cluster and the first 3 s came a
     * round trip later, playing ~0.4 s late.  CYBER_MSE_LOAD_RESET=0: as before, nothing) */
    {
        static int env = -1;
        if (env < 0) { const char *e_ = cyber_getenv("CYBER_MSE_LOAD_RESET"); env = !(e_ && e_[0] == '0'); }
        MediaPlayer *p0 = player_of(video);
        if (env && p0 && !p0->plain) {
            MEDIA_LOG("load() with a MediaSource: detached");
            double t0 = player_time(p0);
            media_queue_event(video, "abort", false);
            media_queue_event(video, "emptied", false);
            if (t0 != 0.0) media_queue_event(video, "timeupdate", false);
            media_element_detach(ctx, video);
            g_dom_needs_layout = 1;
            const char *src = dom_get_attr_str(dom_node_of(video), "src");
            if (src && !strncmp(src, "blob:", 5)) {
                GCValue registry = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__blobRegistry");
                GCValue obj = JS_IsObject(registry) ? JS_GetPropertyStr(ctx, registry, src) : JS_UNDEFINED;
                if (JS_IsObject(obj) && !SAFE_IS_NULL(JS_GetOpaqueHandle(obj, js_media_source_class_id))) {
                    MediaSourceDataHandle ms = JS_GetOpaqueHandle(obj, js_media_source_class_id);
                    /* (closed again by the detach: it may open once more) */
                    if (SAFE_GET_OR(ms, MediaSourceDataHandle, ready_state, 1) == 0) {
                        JS_SetPropertyStr(ctx, video, "__mediaSource", obj);
                        media_element_attach(ctx, video, obj);
                    }
                }
            }
            return;
        }
    }
    media_element_load(ctx, video);
    MediaPlayer *p = player_of(video);
    if (p) p->load_called = true;
}

GCValue media_element_play_resource(JSContextHandle ctx, GCValue video) {
    MEDIA_LOG("play() (resource)");
    GCValue funcs[2] = { GC_UNDEFINED_INIT, GC_UNDEFINED_INIT };
    GCValue promise = JS_NewPromiseCapability(ctx, funcs);
    if (JS_IsException(promise)) return promise;
    MediaPlayer *p = player_ensure(ctx, video);
    if (!p) return promise;
    if (p->error == 4) {
        GCValue args[2] = { JS_NewString(ctx, "The element has no supported source"), JS_NewString(ctx, "NotSupportedError") };
        GCValue e = JS_CallConstructor(ctx, JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "DOMException"), 2, args);
        JS_Call(ctx, funcs[1], JS_UNDEFINED, 1, &e);
        return promise;
    }
    if (p->net == NET_EMPTY) { p->net = NET_NO_SOURCE; p->select_pending = true; }
    if (p->defer_fetch) player_fetch(p);
    if (p->ended) player_seek(p, 0.0);
    if (!JS_IsObject(p->waiters)) {
        p->waiters = JS_NewArray(ctx);
        root_value(p->waiters, true);
    }
    int32_t len = 0;
    JS_ToInt32(ctx, &len, JS_GetPropertyStr(ctx, p->waiters, "length"));
    JS_SetPropertyUint32(ctx, p->waiters, (uint32_t)len, funcs[0]);
    JS_SetPropertyUint32(ctx, p->waiters, (uint32_t)len + 1, funcs[1]);
    p->can_autoplay = false;
    p->poster_off = true;
    if (p->paused) {
        p->paused = false;
        p->base_ms = (unsigned long long)page_clock_now_ms();
        media_queue_event(video, "play", false);
        if (p->ready <= HAVE_CURRENT_DATA) { p->waiting = true; media_queue_event(video, "waiting", false); }
        else player_queue_settle(p, "playing", SETTLE_RESOLVE);
    } else if (p->ready >= HAVE_FUTURE_DATA) {
        player_queue_settle(p, "", SETTLE_RESOLVE);
    }
    player_sync_state(p);
    return promise;
}

bool media_element_source_attached(GCValue video) {
    MediaPlayer *p = player_of(video);
    return p && !p->plain;
}

bool media_element_seeking(GCValue video) {
    MediaPlayer *p = player_of(video);
    return p && p->seeking;
}

int media_element_network_state(GCValue video) {
    MediaPlayer *p = player_of(video);
    return p && p->plain ? p->net : -1;
}

const char *media_element_url(GCValue video) {
    MediaPlayer *p = player_of(video);
    return p && p->plain && p->url ? p->url : "";
}

GCValue media_element_error(JSContextHandle ctx, GCValue video) {
    MediaPlayer *p = player_of(video);
    if (!p || !p->error) return JS_NULL;
    GCValue e = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, e, "code", JS_NewInt32(ctx, p->error));
    JS_SetPropertyStr(ctx, e, "message", JS_NewString(ctx, "MEDIA_ELEMENT_ERROR: Format error"));
    return e;
}

bool media_element_muted(GCValue video) {
    NodeId n = dom_node_of(video);
    return n && (dom_element_state(n) & DOM_ST_MUTED) != 0;
}

void media_element_volume_changed(GCValue video) { media_queue_event(video, "volumechange", false); }

void media_element_set_muted(GCValue video, bool muted) {
    NodeId n = dom_node_of(video);
    if (!n) return;
    bool was = media_element_muted(video);
    uint32_t s = dom_slot(n);
    g_dom.state[s] = (uint16_t)((g_dom.state[s] & ~DOM_ST_MUTED) | DOM_ST_MUTE_SET | (muted ? DOM_ST_MUTED : 0));
    if (was == muted) return;
    dom_mark_dirty(n, DOMF_DIRTY_ATTR);
    dom_request_layout();
    media_element_volume_changed(video);
}

/* Elements with something to play that no script started: a parsed
 * <video src>, or a <source> added to an empty one. */
static void media_scan_elements(JSContextHandle ctx) {
    uint32_t n;
    const NodeId *els = dom_media_elements(&n);
    for (uint32_t i = 0; i < n; i++) {
        NodeId el = els[i];
        if (!dom_valid(el)) continue;
        MediaPlayer *p = NULL;
        for (int k = 0; k < g_nplayers && !p; k++) if (g_players[k]->node == el) p = g_players[k];
        if (p && (!p->plain || p->net != NET_EMPTY || p->select_pending)) continue;
        bool has = dom_get_attr_str(el, "src") != NULL;
        for (NodeId c = dom_first_child(el); c && !has; c = dom_next_sibling(c))
            has = dom_kind(c) == DOM_K_ELEMENT && !strcmp(dom_local_name(c), "source");
        if (!has || !dom_is_connected(el)) continue;
        p = player_ensure(ctx, dom_js(ctx, el));
        if (!p || !p->plain) continue;
        p->net = NET_NO_SOURCE;
        p->select_pending = true;
    }
}

/* The play() promises in waiters: settled, and let go. */
static void settle_waiters(JSContextHandle ctx, GCValue waiters, int settle) {
    if (!JS_IsObject(waiters)) return;
    GCValue value = JS_UNDEFINED;
    if (settle != SETTLE_RESOLVE) {
        bool abort = settle == SETTLE_ABORT;
        GCValue args[2] = {
            JS_NewString(ctx, abort ? "The play() request was interrupted" : "The element has no supported source"),
            JS_NewString(ctx, abort ? "AbortError" : "NotSupportedError") };
        value = JS_CallConstructor(ctx, JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "DOMException"), 2, args);
    }
    int32_t len = 0;
    JS_ToInt32(ctx, &len, JS_GetPropertyStr(ctx, waiters, "length"));
    for (int32_t i = 0; i + 1 < len; i += 2) {
        GCValue fn = JS_GetPropertyUint32(ctx, waiters, (uint32_t)(settle == SETTLE_RESOLVE ? i : i + 1));
        GCValue r = JS_Call(ctx, fn, JS_UNDEFINED, 1, &value);
        if (JS_IsException(r)) JS_GetException(ctx);
    }
    root_value(waiters, false);
}

/* (the resource selection a load() asked for, now, a stable state (HTML 4.8.11.5 "await a stable state"):
 * the load event's wait, where a player with no source left waiting for the next media tick held it a
 * few turns of the page's timers, ~240 ms on YouTube's watch page) */
void media_select_pending_now(JSContextHandle ctx) {
    for (int i = 0; i < g_nplayers; i++)
        if (g_players[i]->select_pending) player_select(ctx, g_players[i]);
}

int media_tick(JSContextHandle ctx) {
    media_video_thread_sync();
    media_scan_elements(ctx);
    for (int i = 0; i < g_nplayers; i++)
        if (g_players[i]->select_pending) player_select(ctx, g_players[i]);
    for (int i = 0; i < g_nplayers; i++) player_update(ctx, g_players[i]);
    if (g_ntasks == 0) return 0;
    /* Fire what is queued now; events these handlers queue wait a turn. */
    int n = g_ntasks;
    MediaTask *tasks = (MediaTask *)malloc((size_t)n * sizeof(MediaTask));
    if (!tasks) return 0;
    memcpy(tasks, g_tasks, (size_t)n * sizeof(MediaTask));
    g_ntasks = 0;
    for (int i = 0; i < n; i++) {
        if (tasks[i].clear_updating) {
            SourceBufferDataHandle sb = JS_GetOpaqueHandle(tasks[i].target, js_source_buffer_class_id);
            if (!SAFE_IS_NULL(sb)) SAFE_SET(sb, SourceBufferDataHandle, updating, 0);
        }
        if (tasks[i].type[0]) media_fire(ctx, tasks[i].target, tasks[i].type);
        if (tasks[i].settle != SETTLE_NONE) settle_waiters(ctx, tasks[i].waiters, tasks[i].settle);
        root_value(tasks[i].target, false);
        /* (each is a task: what awaited it runs before the next) */
        timer_microtask_checkpoint(ctx);
    }
    free(tasks);
    return n;
}

bool media_tick_pending(void) { return g_ntasks > 0; }

bool media_element_attach(JSContextHandle ctx, GCValue video, GCValue ms_obj) {
    MEDIA_LOG("attach");
    MediaSourceDataHandle ms = JS_GetOpaqueHandle(ms_obj, js_media_source_class_id);
    if (SAFE_IS_NULL(ms)) return false;
    media_element_detach(ctx, video);
    MediaPlayer *old = player_of(video);
    if (old) {
        /* (a plain resource before it: what it was doing stops) */
        media_element_load(ctx, video);
        old->select_pending = false;
        if (JS_IsObject(old->waiters)) root_value(old->waiters, false);
        root_value(old->video, false);
        for (int i = 0; i < g_nplayers; i++)
            if (g_players[i] == old) { g_players[i] = g_players[--g_nplayers]; break; }
        free(old->url);
        free(old);
    }
    if (g_nplayers == MAX_PLAYERS) return false;
    MediaPlayer *p = (MediaPlayer *)calloc(1, sizeof(MediaPlayer));
    if (!p) return false;
    p->video = video;
    p->ms = ms_obj;
    p->waiters = JS_UNDEFINED;
    root_value(video, true);
    root_value(ms_obj, true);
    p->node = dom_node_of(video);
    g_media_ctx = ctx;
    p->paused = true;
    p->rate = 1.0;
    p->base_ms = (unsigned long long)page_clock_now_ms();
    g_players[g_nplayers++] = p;
    JS_SetPropertyStr(ctx, ms_obj, "__mediaElement", video);
    SAFE_SET(ms, MediaSourceDataHandle, ready_state, 1);   /* open */
    media_queue_event(video, "loadstart", false);
    media_queue_event(ms_obj, "sourceopen", false);
    return true;
}

void media_element_detach(JSContextHandle ctx, GCValue video) {
    for (int i = 0; i < g_nplayers; i++) {
        MediaPlayer *p = g_players[i];
        if (p->plain || JS_VALUE_GET_HANDLE(p->video) != JS_VALUE_GET_HANDLE(video)) continue;
        MediaSourceDataHandle ms = JS_GetOpaqueHandle(p->ms, js_media_source_class_id);
        if (!SAFE_IS_NULL(ms)) SAFE_SET(ms, MediaSourceDataHandle, ready_state, 0);
        media_queue_event(p->ms, "sourceclose", false);
        JS_SetPropertyStr(ctx, p->ms, "__mediaElement", JS_UNDEFINED);
        root_value(p->video, false);
        root_value(p->ms, false);
        free(p);
        g_players[i] = g_players[--g_nplayers];
        return;
    }
}

bool media_element_active(GCValue video) { return player_of(video) != NULL; }

double media_element_current_time(GCValue video) {
    MediaPlayer *p = player_of(video);
    if (!p) return 0.0;
    return p->plain && p->ready == HAVE_NOTHING ? p->default_start : player_time(p);
}

void media_element_seek(JSContextHandle ctx, GCValue video, double t) {
    if (isnan(t)) return;
    MediaPlayer *p = player_ensure(ctx, video);
    if (!p) return;
    p->poster_off = true;
    if (p->plain) {
        /* (nothing to seek in yet: it starts there) */
        if (p->ready == HAVE_NOTHING) { p->default_start = t; return; }
        double d = player_duration(p);
        if (!isnan(d) && t > d) t = d;
    }
    player_seek(p, t);
}

double media_element_duration(GCValue video) {
    MediaPlayer *p = player_of(video);
    return p ? player_duration(p) : NAN;
}

int media_element_ready_state(GCValue video) {
    MediaPlayer *p = player_of(video);
    return p ? p->ready : 0;
}

bool media_element_paused(GCValue video) {
    MediaPlayer *p = player_of(video);
    return p ? p->paused : true;
}

bool media_element_ended(GCValue video) {
    MediaPlayer *p = player_of(video);
    return p ? p->ended : false;
}

GCValue media_element_buffered(JSContextHandle ctx, GCValue video) {
    MediaPlayer *p = player_of(video);
    MediaRange r[MAX_RANGES];
    int n = p ? player_ranges(ctx, p, r, MAX_RANGES) : 0;
    return make_time_ranges(ctx, r, n);
}

void media_element_play(GCValue video) {
    MEDIA_LOG("play()");
    MediaPlayer *p = player_of(video);
    if (!p || !p->paused) return;
    if (p->ended) { p->t = 0.0; p->ended = false; }
    p->paused = false;
    p->poster_off = true;
    p->base_ms = (unsigned long long)page_clock_now_ms();
    media_queue_event(p->video, "play", false);
    if (p->ready >= HAVE_FUTURE_DATA) media_queue_event(p->video, "playing", false);
    else { p->waiting = true; media_queue_event(p->video, "waiting", false); }
    player_sync_state(p);
}

void media_element_pause(JSContextHandle ctx, GCValue video) {
    (void)ctx;
    MediaPlayer *p = player_of(video);
    if (!p) return;
    p->can_autoplay = false;
    if (p->paused) return;
    player_settle_clock(p);
    p->paused = true;
    p->waiting = false;
    media_queue_event(p->video, "timeupdate", false);
    if (p->plain) player_queue_settle(p, "pause", SETTLE_ABORT);
    else media_queue_event(p->video, "pause", false);
    player_sync_state(p);
}

void media_element_set_rate(JSContextHandle ctx, GCValue video, double rate) {
    MediaPlayer *p = player_ensure(ctx, video);
    if (!p || isnan(rate)) return;
    player_settle_clock(p);
    p->rate = rate;
    media_queue_event(p->video, "ratechange", false);
}

static MediaBuffer *player_video_buffer(JSContextHandle ctx, MediaPlayer *p) {
    MediaBuffer *mbs[8];
    int nb = player_buffers(ctx, p, mbs, 8);
    for (int i = 0; i < nb; i++)
        if (media_buffer_kind(mbs[i]) == MEDIA_KIND_VIDEO) return mbs[i];
    return NULL;
}

void media_element_video_size(JSContextHandle ctx, GCValue video, int *w, int *h) {
    *w = *h = 0;
    MediaPlayer *p = player_of(video);
    MediaBuffer *mb = p ? player_video_buffer(ctx, p) : NULL;
    if (mb) media_buffer_video_size(mb, w, h);
}

/* (a video element's natural size: its video's, once its metadata is in; false none yet) */
bool media_video_natural_size(NodeId node, int *w, int *h) {
    *w = *h = 0;
    for (int i = 0; i < g_nplayers; i++) {
        MediaPlayer *p = g_players[i];
        if (p->node != node || p->ready < HAVE_METADATA) continue;
        MediaBuffer *mb = player_video_buffer(g_media_ctx, p);
        if (mb) media_buffer_video_size(mb, w, h);
        return *w > 0 && *h > 0;
    }
    return false;
}

/* ---- The video thread (a browser's tab) ------------------------------------
 * A playing video's frames go to the GPU process as they come due, from a
 * thread of their own, the GPU process drawing the image's place again from
 * the list it has (as a compositor shows a video in Chrome, not waiting for
 * the page's next frame): on github.com the page's frames came 3-4 a second,
 * and its videos with them. The main thread gives it each playing video's
 * clock (media_video_thread_sync, every turn); a paused or seeking one, and
 * the first frame of each, stay the page's frames'. g_video_sink, set by the
 * tab: the frame to the GPU process. CYBER_VIDEO_THREAD=0: off. */
bool (*g_video_sink)(ImageCache *cache, const char *key, int w, int h, const uint8_t *px);
/* (the same with the frame's YUV planes, which the GPU process makes RGB: no conversion here, 1.5 bytes a
 * pixel sent, not 4. CYBER_VIDEO_YUV=0: RGBA, g_video_sink's) */
bool (*g_video_sink_yuv)(ImageCache *cache, const char *key, const MediaYuv *y);
enum { VID_MAX = 8 };
typedef struct VidEntry {
    NodeId node;
    MediaBuffer *mb;
    double t0, rate;                    /* (its time at wall0, and how fast it moves; 0: still) */
    unsigned long long wall0;
    uint64_t sent_id;
} VidEntry;
static VidEntry g_vid[VID_MAX];
static int g_nvid;
static ImageCache *g_vid_cache;
static pthread_mutex_t g_vid_mu = PTHREAD_MUTEX_INITIALIZER;
/* (held while a buffer's frames are taken and sent: the thread's copies and sends, a page frame's
 * media_video_frame_for_node; a buffer forgotten waits for it.  g_vid_mu only for the list, held
 * briefly: the main thread's turn waited on the thread's 8 MB copies under it) */
static pthread_mutex_t g_vid_busy = PTHREAD_MUTEX_INITIALIZER;
static bool g_vid_started;

/* ---- Sound: each playing, unmuted player's audio buffer, read by the sound device's thread (audio_out.c) at
 * the player's clock, as the video thread reads frames. CYBER_AUDIO=0: none. ---- */
enum { AUD_MAX = 8 };
typedef struct AudEntry {
    MediaBuffer *mb;
    double t0, rate;
    unsigned long long wall0;
    float vol;
} AudEntry;
static AudEntry g_aud[AUD_MAX];
static int g_naud;
static pthread_mutex_t g_aud_mu = PTHREAD_MUTEX_INITIALIZER;
/* (held while the device's thread reads buffers: a buffer forgotten waits for it) */
static pthread_mutex_t g_aud_busy = PTHREAD_MUTEX_INITIALIZER;
/* (the device thread's decoders, one per buffer it reads) */
static struct { MediaBuffer *mb; MediaAudio *a; int idle; } g_aud_dec[AUD_MAX];
static float g_aud_tmp[2 * 4800 * 4];
static volatile LONG g_aud_rate = AUDIO_OUT_RATE;   /* (what aud_fill's frames are at: the device's) */

static void aud_forget(MediaBuffer *mb) {
    pthread_mutex_lock(&g_aud_busy);
    pthread_mutex_lock(&g_aud_mu);
    for (int i = 0; i < g_naud; i++)
        if (g_aud[i].mb == mb) { g_aud[i] = g_aud[--g_naud]; i--; }
    pthread_mutex_unlock(&g_aud_mu);
    for (int k = 0; k < AUD_MAX; k++)
        if (g_aud_dec[k].mb == mb) { media_audio_close(g_aud_dec[k].a); g_aud_dec[k].mb = NULL; g_aud_dec[k].a = NULL; }
    pthread_mutex_unlock(&g_aud_busy);
}

static bool aud_fill(float *out, int frames, double lead_ms, void *ud) {
    (void)ud;
    memset(out, 0, (size_t)frames * 2 * sizeof(float));
    if (frames > 4800 * 4) frames = 4800 * 4;
    pthread_mutex_lock(&g_aud_busy);
    pthread_mutex_lock(&g_aud_mu);
    double now = page_clock_now_ms() + lead_ms;
    AudEntry snap[AUD_MAX];
    int ns = 0;
    for (int i = 0; i < g_naud; i++) if (g_aud[i].rate > 0.0 && g_aud[i].vol > 0.0f) snap[ns++] = g_aud[i];
    pthread_mutex_unlock(&g_aud_mu);
    bool any = false;
    for (int k = 0; k < AUD_MAX; k++) if (g_aud_dec[k].mb) g_aud_dec[k].idle++;
    for (int i = 0; i < ns; i++) {
        AudEntry *e = &snap[i];
        int k = -1;
        for (int j = 0; j < AUD_MAX && k < 0; j++) if (g_aud_dec[j].mb == e->mb) k = j;
        if (k < 0) {
            for (int j = 0; j < AUD_MAX && k < 0; j++) if (!g_aud_dec[j].mb) k = j;
            if (k < 0) continue;
            g_aud_dec[k].a = media_audio_open(e->mb);
            if (!g_aud_dec[k].a) continue;
            g_aud_dec[k].mb = e->mb;
        }
        g_aud_dec[k].idle = 0;
        double t = e->t0 + (now - (double)e->wall0) / 1000.0 * e->rate;
        if (media_audio_read(g_aud_dec[k].a, t, g_aud_tmp, frames, (int)g_aud_rate) <= 0) continue;
        any = true;
        for (int s = 0; s < frames * 2; s++) out[s] += g_aud_tmp[s] * e->vol;
    }
    /* (a buffer not read for a while: its decoder closed, a later read starts again where it is then) */
    for (int k = 0; k < AUD_MAX; k++)
        if (g_aud_dec[k].mb && g_aud_dec[k].idle > 50) { media_audio_close(g_aud_dec[k].a); g_aud_dec[k].mb = NULL; g_aud_dec[k].a = NULL; }
    pthread_mutex_unlock(&g_aud_busy);
    if (any) for (int s = 0; s < frames * 2; s++) out[s] = out[s] > 1.0f ? 1.0f : out[s] < -1.0f ? -1.0f : out[s];
    /* (CYBER_AUDIO_LOG=1: each second, frames given, those with sound, their loudness, the first stream's time) */
    static int log_ = -1;
    if (log_ < 0) { const char *e = cyber_getenv("CYBER_AUDIO_LOG"); log_ = e && e[0] == '1'; }
    if (log_) {
        static double sum_, last_;
        static long given_, loud_;
        given_ += frames;
        if (any) { loud_ += frames; for (int s = 0; s < frames * 2; s++) sum_ += (double)out[s] * out[s]; }
        if (now - last_ > 1000.0) {
            double t0 = ns ? snap[0].t0 + (now - (double)snap[0].wall0) / 1000.0 * snap[0].rate : -1;
            fprintf(stderr, "[audio] %ld frames, %ld with sound, rms %.4f, lead %.1f ms, streams %d, t %.3f\n", given_, loud_,
                    loud_ ? sqrt(sum_ / (loud_ * 2.0)) : 0.0, lead_ms, ns, t0);
            given_ = loud_ = 0;
            sum_ = 0;
            last_ = now;
        }
    }
    return any;
}

/* The ring the tab's sound goes to the GPU process in (the tab's, set by tab_main.c; NULL: played here) */
AudioRing *(*g_audio_ring)(void);
static volatile LONG g_aud_skip;     /* (bumped by the main thread: what the ring has ahead is dropped) */
static float g_aud_pump_buf[2 * AUDIO_RING_FRAMES];
static void *aud_pump(void *arg) {
    (void)arg;
    HANDLE tm = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    LONG skip_seen = 0;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    for (;;) {
        if (tm) {
            LARGE_INTEGER due;
            due.QuadPart = -50000;      /* (5 ms) */
            SetWaitableTimer(tm, &due, 0, NULL, NULL, FALSE);
            WaitForSingleObject(tm, 30);
        } else {
            Sleep(5);
        }
        if (!g_naud) continue;      /* (nothing playing: a read without the lock is enough to wait on) */
        AudioRing *a = g_audio_ring();
        if (!a) continue;
        uint32_t rate = a->rate >= 8000 && a->rate <= 384000 ? a->rate : AUDIO_OUT_RATE;
        if ((LONG)rate != g_aud_rate) InterlockedExchange(&g_aud_rate, (LONG)rate);
        uint64_t wr = a->wr, rd = __atomic_load_n(&a->rd, __ATOMIC_ACQUIRE);
        LONG sk = g_aud_skip;
        if (sk != skip_seen) { skip_seen = sk; __atomic_store_n(&a->skip_to, wr, __ATOMIC_RELEASE); }
        uint64_t from = rd > a->skip_to ? rd : a->skip_to;
        uint64_t ahead = wr > from ? wr - from : 0;
        /* (100 ms written ahead of the device's reads, the device's own lead on top: the thread waits on the
         * buffers' locks behind appends now and then) */
        const uint64_t want = (uint64_t)rate / 10;
        if (ahead >= want) continue;
        int n = (int)(want - ahead);
        if (n > AUDIO_RING_FRAMES / 2) n = AUDIO_RING_FRAMES / 2;
        double lead = a->lead_ms + ahead * 1000.0 / rate;
        if (!aud_fill(g_aud_pump_buf, n, lead, NULL)) continue;
        for (int k = 0; k < n; k++) {
            float *d = a->pcm[(wr + (uint64_t)k) % AUDIO_RING_FRAMES];
            d[0] = g_aud_pump_buf[k * 2];
            d[1] = g_aud_pump_buf[k * 2 + 1];
        }
        __atomic_store_n(&a->wr, wr + (uint64_t)n, __ATOMIC_RELEASE);
    }
    return NULL;
}

static bool aud_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = cyber_getenv("CYBER_AUDIO"); on = !(e && e[0] == '0'); }
    return on && g_video_sink && !page_clock_virtual();
}

static void vid_forget(MediaBuffer *mb) {
    aud_forget(mb);
    pthread_mutex_lock(&g_vid_busy);
    pthread_mutex_lock(&g_vid_mu);
    for (int i = 0; i < g_nvid; i++)
        if (g_vid[i].mb == mb) { g_vid[i] = g_vid[--g_nvid]; i--; }
    pthread_mutex_unlock(&g_vid_mu);
    pthread_mutex_unlock(&g_vid_busy);
}

static bool vid_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = cyber_getenv("CYBER_VIDEO_THREAD"); on = !(e && e[0] == '0'); }
    return on && g_video_sink && !page_clock_virtual();
}

/* (whether the thread has a player's frames: playing, and its first shown) */
static bool vid_owns(NodeId node) {
    bool r = false;
    pthread_mutex_lock(&g_vid_mu);
    for (int i = 0; i < g_nvid; i++) if (g_vid[i].node == node && g_vid[i].rate > 0.0) r = true;
    pthread_mutex_unlock(&g_vid_mu);
    return r;
}

static void *vid_thread(void *arg) {
    (void)arg;
    HANDLE tm = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    for (;;) {
        if (tm) {
            LARGE_INTEGER due;
            due.QuadPart = -40000;      /* (4 ms) */
            SetWaitableTimer(tm, &due, 0, NULL, NULL, FALSE);
            WaitForSingleObject(tm, 20);
        } else {
            Sleep(4);
        }
        /* (the list taken under g_vid_mu; the frames under g_vid_busy alone, which keeps the buffers) */
        pthread_mutex_lock(&g_vid_busy);
        pthread_mutex_lock(&g_vid_mu);
        unsigned long long now = (unsigned long long)page_clock_now_ms();
        VidEntry snap[VID_MAX];
        int ns = 0;
        for (int i = 0; i < g_nvid; i++) if (g_vid[i].rate > 0.0 && g_vid[i].mb) snap[ns++] = g_vid[i];
        ImageCache *cache = g_vid_cache;
        pthread_mutex_unlock(&g_vid_mu);
        for (int i = 0; i < ns; i++) {
            VidEntry *v = &snap[i];
            double t = v->t0 + (double)(now - v->wall0) / 1000.0 * v->rate;
            const uint8_t *px = NULL;
            int w = 0, h = 0;
            uint64_t id = 0;
            static int yuv_on_ = -1;
            if (yuv_on_ < 0) { const char *e = cyber_getenv("CYBER_VIDEO_YUV"); yuv_on_ = !(e && e[0] == '0'); }
            MediaYuv yv;
            yv.w = -1;
            bool yuv_ = yuv_on_ && g_video_sink_yuv && media_buffer_frame_ready_yuv(v->mb, t, &yv);
            if (yuv_) {
                id = yv.id; w = yv.w; h = yv.h;
                if (id == v->sent_id) { if (yv.ref) yv.release(yv.ref); continue; }
            }
            else if (yv.w == 0) continue;   /* (not decoded yet) */
            else if (!media_buffer_frame_ready(v->mb, t, &px, &w, &h, &id) || id == v->sent_id) continue;
            char key[48];
            snprintf(key, sizeof(key), "cyber-video-frame:%u", v->node);
            /* (CYBER_VID_TIME=1: the sink's time per frame, every 200 frames) */
            static int vt_ = -1;
            static double vt_sum_, vt_max_;
            static unsigned vt_n_, vt_drop_;
            if (vt_ < 0) { const char *e = getenv("CYBER_VID_TIME"); vt_ = e && e[0] == '1'; }
            struct timespec t0_, t1_;
            if (vt_) clock_gettime(CLOCK_MONOTONIC, &t0_);
            bool sent_ = yuv_ ? g_video_sink_yuv(cache, key, &yv) : g_video_sink(cache, key, w, h, px);
            if (vt_) {
                clock_gettime(CLOCK_MONOTONIC, &t1_);
                double ms_ = (t1_.tv_sec - t0_.tv_sec) * 1e3 + (t1_.tv_nsec - t0_.tv_nsec) / 1e6;
                vt_sum_ += ms_; if (ms_ > vt_max_) vt_max_ = ms_;
                if (!sent_) vt_drop_++;
                if (++vt_n_ % 200 == 0) {
                    fprintf(stderr, "[vid-time] %u frames %dx%d: sink mean %.2f ms, max %.2f, dropped %u\n", vt_n_, w, h, vt_sum_ / 200, vt_max_, vt_drop_);
                    vt_sum_ = vt_max_ = 0; vt_drop_ = 0;
                }
            }
            {
                /* (CYBER_VID_LOG=1: each frame sent, wall ms and media time) */
                static int vl_ = -1;
                if (vl_ < 0) { const char *e = getenv("CYBER_VID_LOG"); vl_ = e && e[0] == '1'; }
                if (vl_) fprintf(stderr, "[vid-sent] wall %llu t %.3f sent %d\n", (unsigned long long)now, t, (int)sent_);
            }
            if (!sent_) continue;
            pthread_mutex_lock(&g_vid_mu);
            for (int k = 0; k < g_nvid; k++) if (g_vid[k].node == v->node && g_vid[k].mb == v->mb) g_vid[k].sent_id = id;
            pthread_mutex_unlock(&g_vid_mu);
        }
        pthread_mutex_unlock(&g_vid_busy);
    }
    return NULL;
}

/* (the main thread's copy of which videos the thread has, playing: read with no lock, written by
 * media_video_thread_sync on the main thread) */
static NodeId g_vid_main[VID_MAX];
static int g_nvid_main;
/* Whether the video thread puts node's frames into the cache and sends them on (playing, its first
 * frame shown): a page frame names the cached one, the thread's latest, and copies nothing.
 * CYBER_VIDEO_PAGE_PUT=1: the page's frames put it again too, as before. Main thread only. */
bool media_video_thread_has(NodeId node) {
    static int put_ = -1;
    if (put_ < 0) { const char *e = cyber_getenv("CYBER_VIDEO_PAGE_PUT"); put_ = e && e[0] == '1'; }
    if (put_) return false;
    for (int i = 0; i < g_nvid_main; i++) if (g_vid_main[i] == node) return true;
    return false;
}

/* Each turn: the playing players' sound, for the sound device. */
static void media_audio_sync(void) {
    if (!aud_on()) return;
    unsigned long long now = (unsigned long long)page_clock_now_ms();
    AudEntry ne[AUD_MAX];
    int n = 0;
    for (int i = 0; i < g_nplayers && n < AUD_MAX; i++) {
        MediaPlayer *p = g_players[i];
        if (!p->node || p->ready < HAVE_FUTURE_DATA || p->paused || p->waiting || p->seeking || p->ended) continue;
        if (dom_element_state(p->node) & DOM_ST_MUTED) continue;
        HTMLVideoElementHandle vh = JS_GetOpaqueHandle2(g_media_ctx, p->video, js_video_class_id);
        double vol = SAFE_IS_NULL(vh) ? 1.0 : SAFE_GET_OR(vh, HTMLVideoElementHandle, volume, 1.0);
        if (!(vol > 0.0)) continue;
        MediaBuffer *mbs[8];
        int nb = player_buffers(g_media_ctx, p, mbs, 8);
        for (int b = 0; b < nb && n < AUD_MAX; b++) {
            if (media_buffer_kind(mbs[b]) != MEDIA_KIND_AUDIO || !media_buffer_has_init(mbs[b])) continue;
            AudEntry *e = &ne[n++];
            e->mb = mbs[b];
            e->t0 = player_time_at(p, now);
            e->wall0 = now;
            e->rate = p->rate > 0.0 ? p->rate : 0.0;
            e->vol = (float)vol;
        }
    }
    if (!n && !g_naud) return;
    if (!g_media_buffer_destroy_hook) g_media_buffer_destroy_hook = vid_forget;
    pthread_mutex_lock(&g_aud_mu);
    /* (a stream gone, paused or moved off its clock (a seek): the sound written ahead for it dropped) */
    bool skip = false;
    for (int i = 0; i < g_naud && !skip; i++) {
        bool kept = false;
        for (int j = 0; j < n; j++) {
            if (ne[j].mb != g_aud[i].mb) continue;
            double was = g_aud[i].t0 + ((double)now - (double)g_aud[i].wall0) / 1000.0 * g_aud[i].rate;
            kept = fabs(was - ne[j].t0) < 0.1 && fabs(ne[j].vol - g_aud[i].vol) < 0.2f;
        }
        if (!kept && g_aud[i].rate > 0.0) skip = true;
    }
    memcpy(g_aud, ne, sizeof ne);
    g_naud = n;
    pthread_mutex_unlock(&g_aud_mu);
    if (skip) InterlockedIncrement(&g_aud_skip);
    if (skip && cyber_getenv("CYBER_AUDIO_LOG")) fprintf(stderr, "[audio] ahead dropped\n");
    if (!n) return;
    if (!g_audio_ring) { g_aud_rate = audio_out_rate(); audio_out_play(aud_fill, NULL); return; }
    static bool pump_on;
    if (!pump_on) {
        pthread_t th;
        if (pthread_create(&th, NULL, aud_pump, NULL) == 0) { pthread_detach(th); pump_on = true; }
    }
}

/* Each turn, on the main thread: the playing videos' clocks, for the thread. */
void media_video_thread_sync(void) {
    media_audio_sync();
    g_nvid_main = 0;
    if (!vid_on() || !g_vid_cache) return;
    if (!g_vid_started) {
        pthread_t th;
        g_media_buffer_destroy_hook = vid_forget;
        if (pthread_create(&th, NULL, vid_thread, NULL) != 0) return;
        pthread_detach(th);
        g_vid_started = true;
    }
    unsigned long long now = (unsigned long long)page_clock_now_ms();
    pthread_mutex_lock(&g_vid_mu);
    VidEntry was[VID_MAX];
    int nwas = g_nvid;
    memcpy(was, g_vid, sizeof was);
    g_nvid = 0;
    for (int i = 0; i < g_nplayers && g_nvid < VID_MAX; i++) {
        MediaPlayer *p = g_players[i];
        if (!p->node || p->ready < HAVE_CURRENT_DATA || !p->shown_frame) continue;
        MediaBuffer *mb = player_video_buffer(g_media_ctx, p);
        if (!mb) continue;
        bool playing = !(p->paused || p->waiting || p->seeking || p->ready < HAVE_FUTURE_DATA);
        VidEntry *v = &g_vid[g_nvid++];
        memset(v, 0, sizeof *v);
        v->node = p->node;
        v->mb = mb;
        v->t0 = player_time_at(p, now);
        v->wall0 = now;
        v->rate = playing ? p->rate : 0.0;
        v->sent_id = p->shown_frame;
        for (int k = 0; k < nwas; k++) if (was[k].node == p->node && was[k].mb == mb && was[k].sent_id) v->sent_id = was[k].sent_id;
        p->shown_frame = v->sent_id;
        if (v->rate > 0.0 && v->sent_id) g_vid_main[g_nvid_main++] = v->node;
    }
    pthread_mutex_unlock(&g_vid_mu);
}

/* (a frame asked for and not decoded yet at the last refresh: the tab looks again soon, media_video_frame_owed) */
static bool g_frame_owed;
bool media_video_frame_owed(void) { return g_frame_owed; }

bool media_refresh_video_frames(ImageCache *cache) {
    g_refreshing = true;
    g_frame_owed = false;
    g_vid_cache = cache;
    bool any = false;
    for (int i = 0; i < g_nplayers; i++) {
        MediaPlayer *p = g_players[i];
        if (!p->node || p->ready < HAVE_CURRENT_DATA) continue;
        if (vid_on() && p->shown_frame && vid_owns(p->node)) continue;   /* (the video thread's) */
        MediaBuffer *mb = player_video_buffer(g_media_ctx, p);
        const uint8_t *px = NULL;
        int w = 0, h = 0;
        uint64_t id = 0;
        /* (one decoded already: a paused player's seek is shown when its frame is, the last one until then,
         * the main thread not waiting on the decoder; a turn comes back for it) */
        if (!mb) continue;
        if (!p->shown_frame) { if (!media_buffer_frame_at(mb, player_time(p), &px, &w, &h, &id)) continue; }
        else if (!media_buffer_frame_ready(mb, player_time(p), &px, &w, &h, &id)) { g_frame_owed = true; continue; }
        if (id == p->shown_frame) continue;
        p->shown_frame = id;
        p->frame_mb = mb;
        if (w != p->shown_w || h != p->shown_h) {
            p->shown_w = w;
            p->shown_h = h;
            g_dom_needs_layout = 1;     /* a new size: placed anew */
        }
        char key[48];
        snprintf(key, sizeof(key), "cyber-video-frame:%u", p->node);
        image_cache_put_rgba(cache, key, w, h, px);
        any = true;
    }
    return any;
}

bool media_any_player(void) {
    return g_nplayers > 0;
}

bool media_video_playing(void) {
    for (int i = 0; i < g_nplayers; i++) {
        MediaPlayer *p = g_players[i];
        if (!p->paused && !p->waiting && p->ready >= HAVE_FUTURE_DATA) return true;
    }
    return false;
}

/* (a plain resource being fetched with no frame yet: its delaying-the-load-event flag) */
/* (the load trace: the plain players holding the load event) */
void media_log_delays(void) {
    for (int i = 0; i < g_nplayers; i++) {
        MediaPlayer *p = g_players[i];
        if (p->plain && (p->fetching || p->select_pending) && !p->error && p->ready < HAVE_CURRENT_DATA)
            fprintf(stderr, "[load-trace] media holding the load: fetching %d select %d ready %d fetch_ms %llu %.120s\n",
                    p->fetching, p->select_pending, p->ready, p->fetch_ms, p->url ? p->url : "-");
    }
}
bool media_delays_load(void) {
    for (int i = 0; i < g_nplayers; i++) {
        MediaPlayer *p = g_players[i];
        if (p->plain && (p->fetching || p->select_pending) && !p->error && p->ready < HAVE_CURRENT_DATA) return true;
    }
    return false;
}

/* (its show-poster flag: set until it plays or seeks; no player yet, set) */
bool media_poster_shown(NodeId node) {
    for (int i = 0; i < g_nplayers; i++) if (g_players[i]->node == node) return !g_players[i]->poster_off;
    return true;
}

bool media_video_frame_for_node(NodeId node, const uint8_t **rgba,
                                int *w, int *h, uint64_t *frame_id) {
    for (int i = 0; i < g_nplayers; i++) {
        MediaPlayer *p = g_players[i];
        if (p->node != node) continue;
        MediaBuffer *mb = player_video_buffer(g_media_ctx, p);
        /* (the video thread may be taking its frames: one at a time) */
        pthread_mutex_lock(&g_vid_busy);
        bool got_ = mb && media_buffer_frame_at(mb, player_time(p), rgba, w, h, frame_id);
        pthread_mutex_unlock(&g_vid_busy);
        if (got_) p->frame_mb = mb;
        return got_;
    }
    return false;
}

/* (as media_video_frame_for_node, but only a frame decoded already: false while the decoder is still on it,
 * a seek's, its last frame then the caller's to keep showing.  A page frame waited for each seek's frame:
 * scrubbing YouTube's paused player held the main thread ~3 ms a move, and a slow decode a whole frame) */
bool media_video_frame_ready_for_node(NodeId node, const uint8_t **rgba,
                                      int *w, int *h, uint64_t *frame_id) {
    for (int i = 0; i < g_nplayers; i++) {
        MediaPlayer *p = g_players[i];
        if (p->node != node) continue;
        MediaBuffer *mb = player_video_buffer(g_media_ctx, p);
        pthread_mutex_lock(&g_vid_busy);
        bool got_ = mb && media_buffer_frame_ready(mb, player_time(p), rgba, w, h, frame_id);
        pthread_mutex_unlock(&g_vid_busy);
        if (got_) p->frame_mb = mb;
        return got_;
    }
    return false;
}

/* (whether the frame put last for node's video is of the media it plays now: not a source before, YouTube's
 * one <video> for each video it shows, nor before a load()) */
bool media_video_last_frame_current(NodeId node) {
    for (int i = 0; i < g_nplayers; i++) {
        MediaPlayer *p = g_players[i];
        if (p->node != node) continue;
        MediaBuffer *mb = player_video_buffer(g_media_ctx, p);
        return mb && p->frame_mb == (const void *)mb;
    }
    return false;
}
