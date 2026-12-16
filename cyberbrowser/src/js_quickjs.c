#include "cyber_env.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <pthread.h>
#include <ctype.h>
#include <time.h>
#include "js_quickjs.h"
#include "cutils.h"
#include "quickjs.h"
#include "quickjs_gc_unified.h"
#include "browser_api_impl.h"
#include "browser_api_impl_internal.h"
#include "html_dom.h"
#include "dom_js.h"
#include "browser/css_style_decl.h"
#include "css_parser.h"
#include "css_layout.h"
#include "gc_value_helpers.h"
#include "platform.h"
#include "http_download.h"
#include "browser_api_impl_types.h"
#include "dom_wrap.h"
#ifndef _WIN32
#include <sys/resource.h>
#endif

/* JS stack budget: 8 MB, but never more than the thread's real C stack minus
 * a safety margin (Linux/macOS main threads default to 8 MB in total, so an
 * 8 MB budget would let runaway recursion overrun the stack and crash instead
 * of throwing RangeError).  Windows links the browser with a 64 MB stack. */
size_t js_stack_budget(void) {
    size_t want = 8u * 1024 * 1024;
#ifndef _WIN32
    struct rlimit rl;
    if (getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
        size_t margin = 1u * 1024 * 1024;
        size_t avail = rl.rlim_cur > margin * 2 ? (size_t)rl.rlim_cur - margin : (size_t)rl.rlim_cur / 2;
        if (avail < want) want = avail;
    }
#endif
    return want;
}
#include "browser_api_impl_handle_helpers.h"
#include "session_state.h"
#include "cyber_profile.h"
#include "url_utils.h"
#include "url_whatwg.h"
#include "code_cache.h"
#include "media/media_buffer.h"

// Forward declarations from dom_api.c
void dom_node_set_owner_document(JSContextHandle ctx, GCValue node, GCValue doc);
GCValue js_create_document_fragment(JSContextHandle ctx);
GCValue js_document_create_element(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv);
GCValue js_element_querySelector_real(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv);
GCValue js_element_querySelectorAll_real(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv);

// Custom-element reaction stack helpers from misc_api.c
void js_cyber_ce_push_stack(JSContextHandle ctx);
void js_cyber_ce_pop_stack(JSContextHandle ctx);
int js_cyber_ce_upgrade_depth(void);

/* Timer API functions from browser_api_impl.c */
int timer_process_due(JSContextHandle ctx);
int timer_has_pending(void);
void timer_api_reset(void);

/* From QuickJS: last property read on undefined/null (diagnostic) */
extern __thread char g_last_undefined_prop[256];

/* Start URL used for resolving relative stylesheet / fetch URLs. */
extern const char *g_cyber_start_url;

/* Logging wrapper that uses platform abstraction */
static void log_to_file(const char *tag, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    platform_vlog(LOG_LEVEL_INFO, tag, fmt, args);
    va_end(args);
}

#define MAX_CAPTURED_URLS 64
#define URL_MAX_LEN 2048

#ifdef BE_PLATFORM_ANDROID
// Global asset manager for loading browser stubs (Android only)
static AAssetManager *g_asset_mgr = NULL;

// Set the global asset manager (call from main.c during startup)
void js_quickjs_set_asset_manager(AAssetManager *mgr) {
    g_asset_mgr = mgr;
}
#endif

// Forward declarations
GCValue js_dummy_function(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv);
static bool is_http_url(const char *url);
static int collect_user_headers(JSContextHandle ctx, GCValue headers_obj,
                                char header_bufs[][2048], const char **headers_out,
                                int max_count);
static bool js_get_document_origin(JSContextHandle ctx, char *out, size_t out_len);
static bool parse_url_origin(const char *url, char *out, size_t out_len);
static bool is_same_origin(const char *a, const char *b);
static bool cors_requires_preflight(const char *method, const char **headers, int header_count);
static const char *body_default_type(JSContextHandle ctx, GCValue body_val, char *buf, size_t cap);
static bool cors_perform_preflight(JSContextHandle ctx, const char *url, const char *method,
                                   const char **headers, int header_count,
                                   const char *origin, bool credentials,
                                   char *err, size_t err_len);
static bool cors_validate_response_headers(const char *headers, const char *origin,
                                           bool credentials, char *err, size_t err_len);

// CSSStyleDeclaration.removeProperty stub
GCValue js_style_remove_property(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 1) return JS_NewString(ctx, "");
    const char *prop = JS_ToCString(ctx, argv[0]);
    if (!prop) return JS_NewString(ctx, "");
    // Get old value
    GCValue old_val = JS_GetPropertyStr(ctx, this_val, prop);
    const char *old_str = JS_IsString(old_val) ? JS_ToCString(ctx, old_val) : "";
    // Delete the property
    JSAtom atom = JS_NewAtom(ctx, prop);
    JS_DeleteProperty(ctx, this_val, atom, 0);
    JS_FreeAtom(ctx, atom);
    return JS_NewString(ctx, old_str ? old_str : "");
}

// CSSStyleDeclaration.setProperty stub
GCValue js_style_set_property(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 2) return JS_UNDEFINED;
    const char *prop = JS_ToCString(ctx, argv[0]);
    const char *value = JS_ToCString(ctx, argv[1]);
    if (prop && value) {
        JS_SetPropertyStr(ctx, this_val, prop, JS_NewString(ctx, value));
    }
    return JS_UNDEFINED;
}

// CSSStyleDeclaration.getPropertyValue stub
GCValue js_style_get_property_value(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 1) return JS_NewString(ctx, "");
    const char *prop = JS_ToCString(ctx, argv[0]);
    if (!prop) return JS_NewString(ctx, "");
    GCValue val = JS_GetPropertyStr(ctx, this_val, prop);
    if (JS_IsString(val)) {
        return val;
    }
    return JS_NewString(ctx, "");
}

/**
 * Helper: Safely log a QuickJS exception to Android logcat.
 * 
 * This function safely handles JS exceptions by:
 * - Checking if the exception is a valid string before conversion
 * - Avoiding crashes on null/undefined/non-string exception values
 * - Automatically freeing the C string if conversion succeeds
 * 
 * @param ctx       QuickJS context
 * @param tag       Log tag for Android logcat
 * @param fmt       Format string for the log message (should include %s for error)
 * @param get_stack If true, also logs the stack trace if available
 */
extern __thread char g_last_undefined_prop[256];

static void js_quickjs_log_exception(JSContextHandle ctx, const char *tag, const char *fmt, bool get_stack) {
    GCValue exception = JS_GetException(ctx);
    if (JS_IsUndefined(exception) || JS_IsNull(exception)) {
        platform_log(LOG_LEVEL_WARN, tag, fmt, "(undefined/null exception)");
        return;
    }
    
    // Convert exception to string - handles both string exceptions and Error objects
    const char *error = NULL;
    // First try to get the 'message' property for Error objects
    if (!JS_IsString(exception)) {
        GCValue msg_val = JS_GetPropertyStr(ctx, exception, "message");
        if (!JS_IsUndefined(msg_val) && !JS_IsNull(msg_val)) {
            error = JS_ToCString(ctx, msg_val);
        }
    }
    
    // If that didn't work, try converting directly to string
    if (!error) {
        error = JS_ToCString(ctx, exception);
    }
    
    // Log the main error message
    platform_log(LOG_LEVEL_WARN, tag, fmt, error ? error : "(failed to stringify exception)");
    
    // For "cannot read property of undefined" diagnostics, log the last property name
    if (error && strstr(error, "cannot read property")) {
        platform_log(LOG_LEVEL_WARN, tag, "Last undefined property: '%s'", g_last_undefined_prop);
    }
    
    // Optionally log stack trace
    if (get_stack) {
        GCValue stack_val = JS_GetPropertyStr(ctx, exception, "stack");
        if (!JS_IsUndefined(stack_val) && !JS_IsNull(stack_val)) {
            const char *stack = JS_ToCString(ctx, stack_val);
            if (stack) {
                platform_log(LOG_LEVEL_WARN, tag, "Stack: %s", stack);
            }
        }
        // Also try to get the exception name/type
        GCValue name_val = JS_GetPropertyStr(ctx, exception, "name");
        if (!JS_IsUndefined(name_val) && !JS_IsNull(name_val)) {
            const char *name = JS_ToCString(ctx, name_val);
            if (name) {
                platform_log(LOG_LEVEL_WARN, tag, "Exception type: %s", name);
            }
        }
    }
    
    if (error) {
    }
    /* HTML "report an exception": the window's error event (reportError,
     * dom_events.js), as a script that throws does. */
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue report = JS_GetPropertyStr(ctx, global, "reportError");
    if (JS_IsFunction(ctx, report)) {
        GCValue r = JS_Call(ctx, report, global, 1, &exception);
        if (JS_IsException(r)) JS_GetException(ctx);
    }
}

static JSClassID js_http_response_class_id;
JSClassID js_xhr_class_id = 0;
JSClassID js_video_class_id = 0;

// Global state for URL capture
static char g_captured_urls[MAX_CAPTURED_URLS][URL_MAX_LEN];
static int g_captured_url_count = 0;
static pthread_mutex_t g_url_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Global QuickJS runtime and context - initialized once in android_main */
JSRuntimeHandle g_js_runtime = GC_HANDLE_NULL;
/* (CYBER_SAMPLE_JS: the sampler's view of the JS frames) */
int js_sample_frames_hook(char *buf, int n)
{
    extern int JS_SampleFrames(JSRuntimeHandle rt, char *buf, int n, int max);
    /* (CYBER_SAMPLE_JS_DEPTH=<n>: more of each stack, callers far from the leaf) */
    static int depth;
    if (!depth) { const char *e = getenv("CYBER_SAMPLE_JS_DEPTH"); depth = e && atoi(e) > 0 ? atoi(e) : 6; }
    return g_js_runtime ? JS_SampleFrames(g_js_runtime, buf, n, depth) : 0;
}
JSContextHandle g_js_context = GC_HANDLE_NULL;
extern void dom_referrer_apply(JSContextHandle ctx, char *url, size_t cap);

// Record a captured URL
// BUG FIX #1: Fixed buffer overflow using memcpy with explicit length validation
void record_captured_url(const char *url) {
    if (!url) return;
    
    size_t url_len = strlen(url);
    if (url_len == 0 || url_len >= URL_MAX_LEN) {
        return;
    }
    
    /* Log captured URL for debugging decryption */
    /* Check if URL has signature (decrypted) or needs decryption */
    bool has_sig = strstr(url, "sig=") != NULL || strstr(url, "signature=") != NULL;
    bool has_cipher = strstr(url, "signatureCipher=") != NULL || strstr(url, "sc=") != NULL;
    const char *url_type = has_sig ? "[DECRYPTED]" : (has_cipher ? "[ENCRYPTED]" : "[PLAIN]");
    
    log_to_file("js_quickjs", "[URL_CAPTURED] %s %s", url_type, url);
    platform_log(LOG_LEVEL_INFO, "js_quickjs", "[URL_CAPTURED] %s %s", url_type, url);
    
    pthread_mutex_lock(&g_url_mutex);
    
    // Check for duplicates
    for (int i = 0; i < g_captured_url_count; i++) {
        if (strcmp(g_captured_urls[i], url) == 0) {
            pthread_mutex_unlock(&g_url_mutex);
            return;
        }
    }
    
    // Add new URL using memcpy for safe copy
    if (g_captured_url_count < MAX_CAPTURED_URLS) {
        memcpy(g_captured_urls[g_captured_url_count], url, url_len);
        g_captured_urls[g_captured_url_count][url_len] = '\0';
        g_captured_url_count++;
    }
    
    pthread_mutex_unlock(&g_url_mutex);
}

// XMLHttpRequest implementation with full event simulation
// Note: XMLHttpRequest struct is defined in browser_api_impl_types.h

static void js_xhr_finalizer(JSRuntimeHandle rt, GCValue val) {
    // XMLHttpRequest memory is managed by GC, no manual cleanup needed
    // GCValue fields are automatically garbage collected
    (void)rt;
    (void)val;
}

static void js_xhr_mark(JSRuntimeHandle rt, GCValue val, JS_MarkFunc *mark_func) {
    GCHandle xhr_handle = JS_GetOpaqueHandle(val, js_xhr_class_id);
    if (xhr_handle == GC_HANDLE_NULL) return;
    mark_func(rt, xhr_handle);
    XMLHttpRequest *xhr = (XMLHttpRequest *)gc_deref(xhr_handle);
    if (!xhr) return;
    JS_MarkValue(rt, xhr->onload, mark_func);
    JS_MarkValue(rt, xhr->onerror, mark_func);
    JS_MarkValue(rt, xhr->onreadystatechange, mark_func);
    JS_MarkValue(rt, xhr->headers, mark_func);
    JS_MarkValue(rt, xhr->response_text, mark_func);
}

GCValue js_xhr_constructor(JSContextHandle ctx, GCValue new_target, int argc, GCValue *argv) {
    XMLHttpRequestHandle xhr = xhr_create(ctx);
    if (SAFE_IS_NULL(xhr)) return JS_ThrowTypeError(ctx, "XMLHttpRequest internal error");
    
    SAFE_SET(xhr, XMLHttpRequestHandle, headers, JS_NewObject(ctx));
    SAFE_SET(xhr, XMLHttpRequestHandle, onload, JS_NULL);
    SAFE_SET(xhr, XMLHttpRequestHandle, onerror, JS_NULL);
    SAFE_SET(xhr, XMLHttpRequestHandle, onreadystatechange, JS_NULL);
    SAFE_SET(xhr, XMLHttpRequestHandle, response_text, JS_UNDEFINED);
    
    GCValue obj = JS_NewObjectClass(ctx, js_xhr_class_id);
    JS_SetOpaqueHandle(obj, xhr);
    return obj;
}

/* An event at the request: its listeners and its on<type> (dom_events.js). */
static void js_xhr_fire(JSContextHandle ctx, GCValue this_val, const char *type) {
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue ctor = JS_GetPropertyStr(ctx, global, "Event");
    GCValue trusted = JS_GetPropertyStr(ctx, global, "__cyberDispatchTrusted");
    if (!JS_IsFunction(ctx, ctor) || !JS_IsFunction(ctx, trusted)) return;
    GCValue name = JS_NewString(ctx, type);
    GCValue ev = JS_CallConstructor(ctx, ctor, 1, &name);
    if (JS_IsException(ev)) { JS_GetException(ctx); return; }
    GCValue args[2] = { this_val, ev };
    if (JS_IsException(JS_Call(ctx, trusted, JS_UNDEFINED, 2, args))) JS_GetException(ctx);
}

static void js_xhr_fire_state(JSContextHandle ctx, XMLHttpRequestHandle xhr, GCValue this_val, int state) {
    SAFE_SET(xhr, XMLHttpRequestHandle, ready_state, state);
    js_xhr_fire(ctx, this_val, "readystatechange");
}

/* (an asynchronous request's end: its events in a task after send() returned, not during it) */
static GCValue js_xhr_finish_cb(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 2) return JS_UNDEFINED;
    XMLHttpRequestHandle xhr = JS_GetOpaqueHandle2(ctx, argv[0], js_xhr_class_id);
    if (SAFE_IS_NULL(xhr)) return JS_UNDEFINED;
    /* (opened again, or aborted, since: nothing) */
    GCValue gen = JS_GetPropertyStr(ctx, argv[0], "__cyberXhrGen");
    int32_t g0 = 0, g1 = 0;
    JS_ToInt32(ctx, &g0, gen);
    if (argc > 2) JS_ToInt32(ctx, &g1, argv[2]);
    if (g0 != g1) return JS_UNDEFINED;
    if (JS_ToBool(ctx, argv[1])) {
        js_xhr_fire_state(ctx, xhr, argv[0], 2);
        js_xhr_fire_state(ctx, xhr, argv[0], 3);
        js_xhr_fire_state(ctx, xhr, argv[0], 4);
        js_xhr_fire(ctx, argv[0], "load");
    } else {
        js_xhr_fire_state(ctx, xhr, argv[0], 4);
        js_xhr_fire(ctx, argv[0], "error");
    }
    js_xhr_fire(ctx, argv[0], "loadend");
    return JS_UNDEFINED;
}
static bool js_xhr_defer(JSContextHandle ctx, XMLHttpRequestHandle xhr, GCValue this_val, int ok) {
    GCValue sync = JS_GetPropertyStr(ctx, this_val, "__cyberXhrSync");
    if (JS_ToBool(ctx, sync)) return false;
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue st = JS_GetPropertyStr(ctx, global, "setTimeout");
    if (!JS_IsFunction(ctx, st)) return false;
    GCValue gen = JS_GetPropertyStr(ctx, this_val, "__cyberXhrGen");
    int32_t g = 0;
    JS_ToInt32(ctx, &g, gen);
    GCValue cb = JS_NewCFunction(ctx, js_xhr_finish_cb, "xhrFinish", 3);
    GCValue args[5] = { cb, JS_NewInt32(ctx, 0), this_val, JS_NewBool(ctx, ok), JS_NewInt32(ctx, g) };
    GCValue r = JS_Call(ctx, st, global, 5, args);
    if (JS_IsException(r)) { JS_GetException(ctx); return false; }
    SAFE_SET(xhr, XMLHttpRequestHandle, ready_state, 1);   /* (OPENED, till then) */
    return true;
}

static GCValue js_xhr_open(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    XMLHttpRequestHandle xhr = JS_GetOpaqueHandle2(ctx, this_val, js_xhr_class_id);
    if (SAFE_IS_NULL(xhr)) return JS_ThrowTypeError(ctx, "XMLHttpRequest internal error");
    /* (async unless the third argument says not; each open a new generation: a pending end of the last is dropped) */
    JS_DefinePropertyValueStr(ctx, this_val, "__cyberXhrSync", JS_NewBool(ctx, argc > 2 && !JS_IsUndefined(argv[2]) && !JS_ToBool(ctx, argv[2])), JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    {
        GCValue gv = JS_GetPropertyStr(ctx, this_val, "__cyberXhrGen");
        int32_t g = 0;
        JS_ToInt32(ctx, &g, gv);
        JS_DefinePropertyValueStr(ctx, this_val, "__cyberXhrGen", JS_NewInt32(ctx, g + 1), JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    }
    
    const char *method = JS_ToCString(ctx, argv[0]);
    const char *url = JS_ToCString(ctx, argv[1]);
    
    if (method && url) {
        /* A relative URL resolves against the document's. */
        GCValue loc = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "location");
        GCValue hrefv = JS_IsObject(loc) ? JS_GetPropertyStr(ctx, loc, "href") : JS_UNDEFINED;
        const char *base = JS_IsString(hrefv) ? JS_ToCString(ctx, hrefv) : NULL;
        char *abs = wurl_resolve(base && base[0] ? base : NULL, url);
        if (base) JS_FreeCString(ctx, base);
        SAFE_SET_STR(xhr, XMLHttpRequestHandle, method, method);
        SAFE_SET_STR(xhr, XMLHttpRequestHandle, url, abs ? abs : url);
        free(abs);
        SAFE_SET(xhr, XMLHttpRequestHandle, ready_state, 1); // OPENED
        SAFE_SET(xhr, XMLHttpRequestHandle, status, 0);
        SAFE_SET(xhr, XMLHttpRequestHandle, response_text, JS_UNDEFINED);
        SAFE_SET_STR(xhr, XMLHttpRequestHandle, response_headers, "");
        
        // Capture the URL - this is where we intercept requests
        record_captured_url(url);
    }
    
    return JS_UNDEFINED;
}

static GCValue js_xhr_send(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    CP_ACC("XHR send");
    XMLHttpRequestHandle xhr = JS_GetOpaqueHandle2(ctx, this_val, js_xhr_class_id);
    if (SAFE_IS_NULL(xhr)) return JS_ThrowTypeError(ctx, "XMLHttpRequest internal error");
    
    // Request body
    const char *req_body = "";
    if (argc > 0 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
        if (JS_IsString(argv[0])) {
            const char *s = JS_ToCString(ctx, argv[0]);
            if (s) req_body = s;
        } else if (JS_IsObject(argv[0])) {
            GCValue json_str = JS_JSONStringify(ctx, argv[0], JS_UNDEFINED, JS_UNDEFINED);
            if (!JS_IsException(json_str) && JS_IsString(json_str)) {
                const char *s = JS_ToCString(ctx, json_str);
                if (s) req_body = s;
            }
        }
    }
    
    const char *url = SAFE_GET_OR(xhr, XMLHttpRequestHandle, url, "");
    // Standard HTTP(S) handling with CORS enforcement for XHR.
    if (url && is_http_url(url)) {
        const char *method = SAFE_GET_OR(xhr, XMLHttpRequestHandle, method, "");
        bool is_post = (strcasecmp(method, "POST") == 0);
        char origin[512];
        js_get_document_origin(ctx, origin, sizeof(origin));
        char request_origin[512];
        if (!parse_url_origin(url, request_origin, sizeof(request_origin))) {
            strncpy(request_origin, origin, sizeof(request_origin) - 1);
            request_origin[sizeof(request_origin) - 1] = '\0';
        }
        bool same_origin = is_same_origin(origin, request_origin);
        bool credentials = SAFE_GET_OR(xhr, XMLHttpRequestHandle, with_credentials, 0) != 0;
        bool send_credentials = same_origin || credentials;

        char header_bufs[24][2048];
        const char *headers[24];
        int header_count = 0;

        header_count = collect_user_headers(ctx, SAFE_GET_OR(xhr, XMLHttpRequestHandle, headers, JS_NULL), header_bufs, headers, 24);
        bool has_content_type = false;
        bool has_origin = false;
        bool has_referer = false;
        bool has_cookie = false;
        for (int i = 0; i < header_count; i++) {
            if (strncasecmp(headers[i], "Content-Type:", 13) == 0) has_content_type = true;
            if (strncasecmp(headers[i], "Origin:", 7) == 0) has_origin = true;
            if (strncasecmp(headers[i], "Referer:", 8) == 0) has_referer = true;
            if (strncasecmp(headers[i], "Cookie:", 7) == 0) has_cookie = true;
        }
        char ct_type[256], ct_header[300];
        const char *ct = is_post && req_body[0] && !has_content_type
            ? body_default_type(ctx, argc > 0 ? argv[0] : JS_UNDEFINED, ct_type, sizeof(ct_type)) : NULL;
        if (ct && header_count < 24) {
            snprintf(ct_header, sizeof(ct_header), "Content-Type: %s", ct);
            headers[header_count++] = ct_header;
        }
        if (header_count < 24) headers[header_count++] = "Accept: */*";

        char origin_header[512];
        char referer_header[1024];
        char cookie_header[2048];
        /* (an Origin header across origins, or for a method other than GET and HEAD) */
        if (!has_origin && (!same_origin || (strcasecmp(method, "GET") && strcasecmp(method, "HEAD")))) {
            snprintf(origin_header, sizeof(origin_header), "Origin: %s", origin);
            if (header_count < 24) headers[header_count++] = origin_header;
        }
        if (!has_referer) {
            char doc_url[2048];
            doc_url[0] = '\0';
            GCValue global = JS_GetGlobalObject(ctx);
            GCValue location = JS_GetPropertyStr(ctx, global, "location");
            if (JS_IsObject(location)) {
                GCValue href = JS_GetPropertyStr(ctx, location, "href");
                const char *s = JS_IsString(href) ? JS_ToCString(ctx, href) : NULL;
                if (s) {
                    strncpy(doc_url, s, sizeof(doc_url) - 1);
                    doc_url[sizeof(doc_url) - 1] = '\0';
                    JS_FreeCString(ctx, s);
                }
            }
            dom_referrer_apply(ctx, doc_url, sizeof(doc_url));
            if (doc_url[0]) {
                snprintf(referer_header, sizeof(referer_header), "Referer: %s", doc_url);
                if (header_count < 24) headers[header_count++] = referer_header;
            }
        }
        if (send_credentials && !has_cookie) {
            const char *cookies = platform_http_get_cookies_for_request(url);
            if (cookies && cookies[0]) {
                snprintf(cookie_header, sizeof(cookie_header), "Cookie: %s", cookies);
                if (header_count < 24) headers[header_count++] = cookie_header;
                has_cookie = true;
            }
        }
        if (!send_credentials && !has_cookie) {
            if (header_count < 24) headers[header_count++] = "Cookie:";
            has_cookie = true;
        }

        /* Its own mode, as fetch's (the thread's may be the page's navigation,
         * when a script sends it while the page loads). */
        HttpRequestContext was_ctx;
        http_request_context_get(&was_ctx);
        http_request_context_set(same_origin ? HTTP_MODE_NO_CORS : HTTP_MODE_CORS, origin);

        if (!same_origin) {
            if (cors_requires_preflight(method, headers, header_count)) {
                char preflight_err[256] = {0};
                bool preflight_ok = cors_perform_preflight(ctx, url, method, headers, header_count,
                                                           origin, credentials,
                                                           preflight_err, sizeof(preflight_err));
                if (!preflight_ok) {
                    http_request_context_set(was_ctx.mode, was_ctx.initiator);
                    platform_log(LOG_LEVEL_WARN, "js_xhr_send", "CORS preflight failed: %s", preflight_err);
                    SAFE_SET(xhr, XMLHttpRequestHandle, status, 0);
                    SAFE_SET(xhr, XMLHttpRequestHandle, response_text, JS_UNDEFINED);
                    js_xhr_fire_state(ctx, xhr, this_val, 4);
                    js_xhr_fire(ctx, this_val, "error");
                    return JS_UNDEFINED;
                }
            }
        }

        PlatformHttpBuffer response_buffer = {0};
        char error_buf[256] = {0};
        int status_code = 0;
        size_t req_body_len = strlen(req_body);

        bool success = platform_http_request(url, method,
                                              is_post && req_body_len > 0 ? req_body : NULL,
                                              req_body_len,
                                              headers, header_count,
                                              &response_buffer, &status_code,
                                              error_buf, sizeof(error_buf));
        http_request_context_set(was_ctx.mode, was_ctx.initiator);

        if (success && response_buffer.data && status_code >= 200 && status_code < 300) {
            if (!same_origin) {
                char cors_err[256] = {0};
                if (!cors_validate_response_headers(response_buffer.headers, origin, credentials,
                                                    cors_err, sizeof(cors_err))) {
                    platform_http_free_buffer(&response_buffer);
                    platform_log(LOG_LEVEL_WARN, "js_xhr_send", "%s", cors_err);
                    SAFE_SET(xhr, XMLHttpRequestHandle, status, 0);
                    SAFE_SET(xhr, XMLHttpRequestHandle, response_text, JS_UNDEFINED);
                    js_xhr_fire_state(ctx, xhr, this_val, 4);
                    js_xhr_fire(ctx, this_val, "error");
                    return JS_UNDEFINED;
                }
            }
            SAFE_SET(xhr, XMLHttpRequestHandle, status, status_code);
            SAFE_SET(xhr, XMLHttpRequestHandle, response_text,
                     JS_NewStringLen(ctx, response_buffer.data, strnlen(response_buffer.data, response_buffer.size)));
            /* (the body's bytes as they came: an arraybuffer or blob response's, platform_api.js) */
            JS_DefinePropertyValueStr(ctx, this_val, "__cyberXhrBytes",
                                      JS_NewArrayBufferCopy(ctx, (const uint8_t *)(response_buffer.data ? response_buffer.data : ""), response_buffer.data ? response_buffer.size : 0),
                                      JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
            if (response_buffer.headers && response_buffer.headers_size > 0) {
                char rh[2048];
                size_t copy_len = response_buffer.headers_size;
                if (copy_len >= sizeof(rh)) copy_len = sizeof(rh) - 1;
                memcpy(rh, response_buffer.headers, copy_len);
                rh[copy_len] = '\0';
                SAFE_SET_STR(xhr, XMLHttpRequestHandle, response_headers, rh);
            } else {
                char rh[2048];
                snprintf(rh, sizeof(rh), "HTTP/1.1 %d OK\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n", status_code, response_buffer.size);
                SAFE_SET_STR(xhr, XMLHttpRequestHandle, response_headers, rh);
            }
            platform_http_free_buffer(&response_buffer);
            if (js_xhr_defer(ctx, xhr, this_val, 1)) return JS_UNDEFINED;
            js_xhr_fire_state(ctx, xhr, this_val, 2);
            js_xhr_fire_state(ctx, xhr, this_val, 3);
            js_xhr_fire_state(ctx, xhr, this_val, 4);
            js_xhr_fire(ctx, this_val, "load");
            js_xhr_fire(ctx, this_val, "loadend");
            return JS_UNDEFINED;
        } else {
            platform_http_free_buffer(&response_buffer);
            SAFE_SET(xhr, XMLHttpRequestHandle, status, 0);
            SAFE_SET(xhr, XMLHttpRequestHandle, response_text, JS_UNDEFINED);
            if (js_xhr_defer(ctx, xhr, this_val, 0)) return JS_UNDEFINED;
            js_xhr_fire_state(ctx, xhr, this_val, 4);
            js_xhr_fire(ctx, this_val, "error");
            js_xhr_fire(ctx, this_val, "loadend");
            return JS_UNDEFINED;
        }
    }

    // Fallback for non-network URLs
    SAFE_SET(xhr, XMLHttpRequestHandle, ready_state, 4); // DONE
    SAFE_SET(xhr, XMLHttpRequestHandle, status, 200);
    SAFE_SET(xhr, XMLHttpRequestHandle, response_text, JS_NewString(ctx, "{}"));
    
    js_xhr_fire(ctx, this_val, "readystatechange");
    js_xhr_fire(ctx, this_val, "load");
    
    return JS_UNDEFINED;
}

// overrideMimeType(type): responses are always read as text here, so nothing changes.
static GCValue js_xhr_override_mime_type(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    XMLHttpRequestHandle xhr = JS_GetOpaqueHandle2(ctx, this_val, js_xhr_class_id);
    if (SAFE_IS_NULL(xhr)) return JS_ThrowTypeError(ctx, "XMLHttpRequest internal error");
    return JS_UNDEFINED;
}

static GCValue js_xhr_set_request_header(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    XMLHttpRequestHandle xhr = JS_GetOpaqueHandle2(ctx, this_val, js_xhr_class_id);
    if (SAFE_IS_NULL(xhr)) return JS_ThrowTypeError(ctx, "XMLHttpRequest internal error");
    if (argc < 2) return JS_UNDEFINED;
    const char *name = JS_ToCString(ctx, argv[0]);
    const char *value = JS_ToCString(ctx, argv[1]);
    if (name && value) {
        JS_SetPropertyStr(ctx, SAFE_GET_OR(xhr, XMLHttpRequestHandle, headers, JS_NULL), name, JS_NewString(ctx, value));
    }
    return JS_UNDEFINED;
}

/* (a header value: a byte string, each byte the code point of its value, Fetch's "isomorphic decode") */
static GCValue js_new_isomorphic(JSContextHandle ctx, const char *s, size_t n) {
    char stackb[1024];
    char *o = n * 2 + 1 <= sizeof stackb ? stackb : (char *)malloc(n * 2 + 1);
    if (!o) return JS_NewStringLen(ctx, s, n);
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) o[k++] = (char)c;
        else { o[k++] = (char)(0xC0 | (c >> 6)); o[k++] = (char)(0x80 | (c & 0x3F)); }
    }
    GCValue v = JS_NewStringLen(ctx, o, k);
    if (o != stackb) free(o);
    return v;
}

static GCValue js_xhr_get_response_header(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    XMLHttpRequestHandle xhr = JS_GetOpaqueHandle2(ctx, this_val, js_xhr_class_id);
    if (SAFE_IS_NULL(xhr)) return JS_ThrowTypeError(ctx, "XMLHttpRequest internal error");
    if (argc < 1) return JS_NULL;
    const char *name = JS_ToCString(ctx, argv[0]);
    if (!name) return JS_NULL;
    const char *headers = SAFE_GET_OR(xhr, XMLHttpRequestHandle, response_headers, "");
    size_t name_len = strlen(name);
    const char *p = headers;
    while (*p) {
        const char *line_end = strchr(p, '\n');
        if (!line_end) line_end = p + strlen(p);
        const char *colon = (const char*)memchr(p, ':', line_end - p);
        if (colon) {
            const char *key = p;
            size_t key_len = colon - p;
            while (key_len > 0 && (key[key_len - 1] == ' ' || key[key_len - 1] == '\t')) key_len--;
            if (key_len == name_len && strncasecmp(key, name, name_len) == 0) {
                const char *val = colon + 1;
                while (val < line_end && (*val == ' ' || *val == '\t')) val++;
                size_t val_len = line_end - val;
                while (val_len > 0 && (val[val_len - 1] == '\r' || val[val_len - 1] == '\n')) val_len--;
                char buf[512];
                if (val_len >= sizeof(buf)) val_len = sizeof(buf) - 1;
                memcpy(buf, val, val_len);
                buf[val_len] = '\0';
                return js_new_isomorphic(ctx, buf, val_len);
            }
        }
        p = line_end;
        if (*p == '\n') p++;
    }
    return JS_NULL;
}

static GCValue js_xhr_get_all_response_headers(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    XMLHttpRequestHandle xhr = JS_GetOpaqueHandle2(ctx, this_val, js_xhr_class_id);
    if (SAFE_IS_NULL(xhr)) return JS_ThrowTypeError(ctx, "XMLHttpRequest internal error");
    const char *arh = SAFE_GET_OR(xhr, XMLHttpRequestHandle, response_headers, "");
    return js_new_isomorphic(ctx, arh, strlen(arh));
}

static GCValue js_xhr_get_with_credentials(JSContextHandle ctx, GCValue this_val) {
    XMLHttpRequestHandle xhr = JS_GetOpaqueHandle2(ctx, this_val, js_xhr_class_id);
    if (SAFE_IS_NULL(xhr)) return JS_ThrowTypeError(ctx, "XMLHttpRequest internal error");
    return JS_NewBool(ctx, SAFE_GET_OR(xhr, XMLHttpRequestHandle, with_credentials, 0));
}

static GCValue js_xhr_set_with_credentials(JSContextHandle ctx, GCValue this_val, GCValue val) {
    XMLHttpRequestHandle xhr = JS_GetOpaqueHandle2(ctx, this_val, js_xhr_class_id);
    if (SAFE_IS_NULL(xhr)) return JS_ThrowTypeError(ctx, "XMLHttpRequest internal error");
    SAFE_SET(xhr, XMLHttpRequestHandle, with_credentials, JS_ToBool(ctx, val) ? 1 : 0);
    return JS_UNDEFINED;
}

static GCValue js_xhr_get_ready_state(JSContextHandle ctx, GCValue this_val) {
    XMLHttpRequestHandle xhr = JS_GetOpaqueHandle2(ctx, this_val, js_xhr_class_id);
    if (SAFE_IS_NULL(xhr)) return JS_ThrowTypeError(ctx, "XMLHttpRequest internal error");
    return JS_NewInt32(ctx, SAFE_GET_OR(xhr, XMLHttpRequestHandle, ready_state, 0));
}

static GCValue js_xhr_get_status(JSContextHandle ctx, GCValue this_val) {
    XMLHttpRequestHandle xhr = JS_GetOpaqueHandle2(ctx, this_val, js_xhr_class_id);
    if (SAFE_IS_NULL(xhr)) return JS_ThrowTypeError(ctx, "XMLHttpRequest internal error");
    return JS_NewInt32(ctx, SAFE_GET_OR(xhr, XMLHttpRequestHandle, status, 0));
}

static GCValue js_xhr_get_response_text(JSContextHandle ctx, GCValue this_val) {
    XMLHttpRequestHandle xhr = JS_GetOpaqueHandle2(ctx, this_val, js_xhr_class_id);
    if (SAFE_IS_NULL(xhr)) return JS_ThrowTypeError(ctx, "XMLHttpRequest internal error");
    GCValue text = SAFE_GET_OR(xhr, XMLHttpRequestHandle, response_text, JS_UNDEFINED);
    return JS_IsString(text) ? text : JS_NewString(ctx, "");
}

const JSCFunctionListEntry js_xhr_proto_funcs[] = {
    JS_CFUNC_DEF("open", 3, js_xhr_open),
    JS_CFUNC_DEF("send", 1, js_xhr_send),
    JS_CFUNC_DEF("setRequestHeader", 2, js_xhr_set_request_header),
    JS_CFUNC_DEF("overrideMimeType", 1, js_xhr_override_mime_type),
    JS_CFUNC_DEF("getResponseHeader", 1, js_xhr_get_response_header),
    JS_CFUNC_DEF("getAllResponseHeaders", 0, js_xhr_get_all_response_headers),
    JS_CGETSET_DEF("readyState", js_xhr_get_ready_state, NULL),
    JS_CGETSET_DEF("status", js_xhr_get_status, NULL),
    JS_CGETSET_DEF("responseText", js_xhr_get_response_text, NULL),
    JS_CGETSET_DEF("withCredentials", js_xhr_get_with_credentials, js_xhr_set_with_credentials),
    JS_PROP_STRING_DEF("responseType", "", JS_PROP_WRITABLE),
};
const size_t js_xhr_proto_funcs_count = sizeof(js_xhr_proto_funcs) / sizeof(js_xhr_proto_funcs[0]);

// HTMLVideoElement implementation
// Note: HTMLVideoElement struct is defined in browser_api_impl_types.h

static void js_video_finalizer(JSRuntimeHandle rt, GCValue val) {
    (void)rt;
    GCHandle vh = JS_GetOpaqueHandle(val, js_video_class_id);
    HTMLVideoElement *v = vh ? (HTMLVideoElement *)gc_deref(vh) : NULL;
    if (v) dom_wrap_finalize(v->dom_node, val);
}

static void js_video_mark(JSRuntimeHandle rt, GCValue val, JS_MarkFunc *mark_func) {
    GCHandle video_handle = JS_GetOpaqueHandle(val, js_video_class_id);
    if (video_handle == GC_HANDLE_NULL) return;
    mark_func(rt, video_handle);
    HTMLVideoElement *vid = (HTMLVideoElement *)gc_deref(video_handle);
    if (!vid) return;
    JS_MarkValue(rt, vid->onloadstart, mark_func);
    JS_MarkValue(rt, vid->onloadedmetadata, mark_func);
    JS_MarkValue(rt, vid->oncanplay, mark_func);
    JS_MarkValue(rt, vid->onplay, mark_func);
    JS_MarkValue(rt, vid->onplaying, mark_func);
    JS_MarkValue(rt, vid->onerror, mark_func);
    JS_MarkValue(rt, vid->onvolumechange, mark_func);
    /* The DomWrap record and what it holds (tree object, style objects):
     * marking only the record would let those be collected while the
     * <video> wrapper is alive. */
    if (vid->dom_node != GC_HANDLE_NULL)
        dom_wrap_mark(rt, vid->dom_node, mark_func);
}

GCValue js_video_constructor(JSContextHandle ctx, GCValue new_target, int argc, GCValue *argv) {
    HTMLVideoElementHandle vid = video_create(ctx);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    
    SAFE_SET(vid, HTMLVideoElementHandle, onloadstart, JS_NULL);
    SAFE_SET(vid, HTMLVideoElementHandle, onloadedmetadata, JS_NULL);
    SAFE_SET(vid, HTMLVideoElementHandle, oncanplay, JS_NULL);
    SAFE_SET(vid, HTMLVideoElementHandle, onplay, JS_NULL);
    SAFE_SET(vid, HTMLVideoElementHandle, onplaying, JS_NULL);
    SAFE_SET(vid, HTMLVideoElementHandle, onerror, JS_NULL);
    SAFE_SET(vid, HTMLVideoElementHandle, onvolumechange, JS_NULL);
    
    GCValue obj = JS_NewObjectClass(ctx, js_video_class_id);
    JS_SetOpaqueHandle(obj, vid);

    /* Give the element a real DOM node backing so Element.prototype getters
     * (tagName, style, attributes, ...) work.  Previously tagName/style were
     * set with JS_SetPropertyStr, which silently fails because Element.prototype
     * defines those as getter-only accessors, leaving the video element with no
     * usable tagName or style (YouTube's player then crashes in g.lz sizing the
     * video container). */
    SAFE_SET_HANDLE(vid, HTMLVideoElementHandle, dom_node, dom_wrap_new(DOM_NULL));
    /* Constructed by script (new HTMLVideoElement()): a fresh store element.
     * The wrapper factory passes a null new_target and binds its own node. */
    if (!JS_IsNull(new_target)) dom_bind(ctx, dom_create_element_str("video", 5, g_dom_document), obj);

    /* clientWidth/offsetWidth/... are Element.prototype layout getters. */
    return obj;
}

static GCValue js_video_load(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    media_element_load_called(ctx, this_val);
    return JS_UNDEFINED;
}

static GCValue js_video_play(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    if (media_element_source_attached(this_val)) {
        media_element_play(this_val);
        return js_create_empty_resolved_promise(ctx);
    }
    return media_element_play_resource(ctx, this_val);
}

static GCValue js_video_pause(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    if (media_element_active(this_val)) media_element_pause(ctx, this_val);
    return JS_UNDEFINED;
}

static GCValue js_video_set_src(JSContextHandle ctx, GCValue this_val, GCValue val) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    
    const char *src = JS_ToCString(ctx, val);
    /* (the attribute: its change starts the load, js_video_src_attr_changed) */
    GCValue arg[2] = { JS_NewString(ctx, "src"), JS_NewString(ctx, src ? src : "") };
    GCValue r = JS_Call(ctx, JS_GetPropertyStr(ctx, this_val, "setAttribute"), this_val, 2, arg);
    return JS_IsException(r) ? r : JS_UNDEFINED;
}

/* The src attribute was set (browser/dom_api.c): the media element loads. */
void js_video_src_attr_changed(JSContextHandle ctx, GCValue el, const char *src) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, el, js_video_class_id);
    if (SAFE_IS_NULL(vid)) { JS_GetException(ctx); return; }
    SAFE_SET_STR(vid, HTMLVideoElementHandle, src, src);
    record_captured_url(src);
    /* (in a document with no browsing context, a template's contents: no load, nor later where it is moved) */
    {
        NodeId own_ = dom_owner(dom_node_of(el));
        if (own_ && (dom_flags(own_) & DOMF_INERT_DOC)) return;
    }

    // Resolve blob: URLs back to the registered object (MediaSource, Blob, etc.)
    if (strncmp(src, "blob:", 5) == 0) {
        GCValue global_obj = JS_GetGlobalObject(ctx);
        GCValue registry = JS_GetPropertyStr(ctx, global_obj, "__blobRegistry");
        if (!JS_IsUndefined(registry) && !JS_IsNull(registry)) {
            GCValue obj = JS_GetPropertyStr(ctx, registry, src);
            if (!JS_IsUndefined(obj) && !JS_IsNull(obj)) {
                JS_SetPropertyStr(ctx, el, "__mediaSource", obj);
                /* A MediaSource attaches: it opens and the player runs. */
                MediaSourceDataHandle ms = JS_GetOpaqueHandle(obj, js_media_source_class_id);
                if (!SAFE_IS_NULL(ms)) {
                    JS_SetPropertyStr(ctx, el, "__blobUrl", JS_NewString(ctx, src));
                    media_element_attach(ctx, el, obj);
                    return;
                }
            }
        }
    }
    media_element_detach(ctx, el);
    media_element_load(ctx, el);
}

static GCValue js_video_get_src(JSContextHandle ctx, GCValue this_val) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    const char *attr = dom_attr(dom_node_of(this_val), "src");
    if (!attr) return JS_NewString(ctx, "");
    char *url = dom_resolve_document_url(ctx, attr);
    GCValue v = JS_NewString(ctx, url ? url : attr);
    free(url);
    return v;
}

static GCValue js_video_get_current_src(JSContextHandle ctx, GCValue this_val) {
    return JS_NewString(ctx, media_element_url(this_val));
}

static GCValue js_video_get_seeking(JSContextHandle ctx, GCValue this_val) {
    (void)ctx;
    return JS_NewBool(ctx, media_element_seeking(this_val));
}

static GCValue js_video_get_error(JSContextHandle ctx, GCValue this_val) {
    return media_element_error(ctx, this_val);
}

static GCValue js_video_get_current_time(JSContextHandle ctx, GCValue this_val) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    if (media_element_active(this_val)) return JS_NewFloat64(ctx, media_element_current_time(this_val));
    return JS_NewFloat64(ctx, SAFE_GET_OR(vid, HTMLVideoElementHandle, current_time, 0.0));
}

static GCValue js_video_set_current_time(JSContextHandle ctx, GCValue this_val, GCValue val) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    double time;
    JS_ToFloat64(ctx, &time, val);
    media_element_seek(ctx, this_val, time);
    SAFE_SET(vid, HTMLVideoElementHandle, current_time, time);
    return JS_UNDEFINED;
}

static GCValue js_video_get_duration(JSContextHandle ctx, GCValue this_val) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    return JS_NewFloat64(ctx, media_element_duration(this_val));
}

static GCValue js_video_get_paused(JSContextHandle ctx, GCValue this_val) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    return JS_NewBool(ctx, media_element_paused(this_val));
}

static GCValue js_video_get_ready_state(JSContextHandle ctx, GCValue this_val) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    if (media_element_active(this_val)) return JS_NewInt32(ctx, media_element_ready_state(this_val));
    return JS_NewInt32(ctx, SAFE_GET_OR(vid, HTMLVideoElementHandle, ready_state, 0));
}

static GCValue js_video_get_video_width(JSContextHandle ctx, GCValue this_val) {
    int w = 0, h = 0;
    media_element_video_size(ctx, this_val, &w, &h);
    return JS_NewInt32(ctx, w);
}

static GCValue js_video_get_video_height(JSContextHandle ctx, GCValue this_val) {
    int w = 0, h = 0;
    media_element_video_size(ctx, this_val, &w, &h);
    return JS_NewInt32(ctx, h);
}

static GCValue js_video_get_network_state(JSContextHandle ctx, GCValue this_val) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    int state = media_element_network_state(this_val);
    if (state < 0) state = SAFE_GET_OR(vid, HTMLVideoElementHandle, network_state, 0);
    /* (a <source> child and no src: resource selection's first step is done) */
    NodeId n = state ? DOM_NULL : dom_node_of(this_val);
    if (n && !dom_get_attr_str(n, "src"))
        for (NodeId c = dom_first_child(n); c; c = dom_next_sibling(c))
            if (dom_kind(c) == DOM_K_ELEMENT && !strcmp(dom_local_name(c), "source")) return JS_NewInt32(ctx, 3);
    return JS_NewInt32(ctx, state);
}

static bool strcasestr_ascii(const char *h, const char *n) {
    size_t nl = strlen(n);
    for (; h && *h; h++) if (!strncasecmp(h, n, nl)) return true;
    return false;
}
static GCValue js_video_can_play_type(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 1) return JS_NewString(ctx, "");
    const char *type = JS_ToCString(ctx, argv[0]);
    if (!type) return JS_NewString(ctx, "");
    /* What the decoders handle (src/media/media_buffer.c); no HLS. */
    /* (a container alone: maybe; with its codecs named: probably) */
    if (!media_type_supported(type)) return JS_NewString(ctx, "");
    /* (a codecs parameter with a value in it: probably; none, or empty: maybe) */
    const char *cp = NULL;
    for (const char *p = type; *p && !cp; p++) if (!strncasecmp(p, "codecs", 6)) cp = p;
    bool named = false;
    if (cp) {
        const char *q = cp + 6;
        while (*q == ' ') q++;
        if (*q == '=') { q++; while (*q == ' ' || *q == '"') q++; named = *q && *q != ';'; }
    }
    return JS_NewString(ctx, named ? "probably" : "maybe");
}

static GCValue js_video_create_time_ranges_start(JSContextHandle c, GCValue t, int argc_unused, GCValue *argv_unused)
{
    GCValue s = JS_GetPropertyStr(c, t, "__start");
    double v = 0; JS_ToFloat64(c, &v, s); return JS_NewFloat64(c, v);
}


static GCValue js_video_create_time_ranges_end(JSContextHandle c, GCValue t, int argc_unused, GCValue *argv_unused)
{
    GCValue e = JS_GetPropertyStr(c, t, "__end");
    double v = 0; JS_ToFloat64(c, &v, e); return JS_NewFloat64(c, v);
}

static GCValue js_video_create_time_ranges(JSContextHandle ctx, double start, double end) {
    GCValue ranges = JS_NewObject(ctx);
    if (end > start) {
        JS_SetPropertyStr(ctx, ranges, "length", JS_NewInt32(ctx, 1));
        JS_SetPropertyStr(ctx, ranges, "__start", JS_NewFloat64(ctx, start));
        JS_SetPropertyStr(ctx, ranges, "__end", JS_NewFloat64(ctx, end));
    } else {
        JS_SetPropertyStr(ctx, ranges, "length", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, ranges, "__start", JS_NewFloat64(ctx, 0));
        JS_SetPropertyStr(ctx, ranges, "__end", JS_NewFloat64(ctx, 0));
    }
    JS_SetPropertyStr(ctx, ranges, "start",
        JS_NewCFunction(ctx, js_video_create_time_ranges_start, "start", 1));
    JS_SetPropertyStr(ctx, ranges, "end",
        JS_NewCFunction(ctx, js_video_create_time_ranges_end, "end", 1));
    return ranges;
}


static GCValue js_video_create_track_list_getTrackById(JSContextHandle ctx_unused, GCValue this_val_unused, int argc_unused, GCValue *argv_unused)
{
    return JS_NULL;
}

static GCValue js_video_create_track_list(JSContextHandle ctx) {
    GCValue list = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, list, "length", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, list, "getTrackById", JS_NewCFunction(ctx, js_video_create_track_list_getTrackById, "getTrackById", 1));
    js_media_make_event_target(ctx, list);
    return list;
}

static GCValue js_video_get_buffered(JSContextHandle ctx, GCValue this_val) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    if (media_element_active(this_val)) return media_element_buffered(ctx, this_val);
    double dur = SAFE_GET_OR(vid, HTMLVideoElementHandle, duration, 0.0);
    if (dur > 0 && SAFE_GET_OR(vid, HTMLVideoElementHandle, ready_state, 0) >= 1)
        return js_video_create_time_ranges(ctx, 0.0, dur);
    return js_video_create_time_ranges(ctx, 0.0, 0.0);
}

static GCValue js_video_get_played(JSContextHandle ctx, GCValue this_val) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    double t = SAFE_GET_OR(vid, HTMLVideoElementHandle, current_time, 0.0);
    if (t > 0)
        return js_video_create_time_ranges(ctx, 0.0, t);
    return js_video_create_time_ranges(ctx, 0.0, 0.0);
}

static GCValue js_video_get_seekable(JSContextHandle ctx, GCValue this_val) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    double dur = media_element_duration(this_val);
    if (dur > 0)
        return js_video_create_time_ranges(ctx, 0.0, dur);
    return js_video_create_time_ranges(ctx, 0.0, 0.0);
}

static GCValue js_video_get_ended(JSContextHandle ctx, GCValue this_val) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    if (media_element_active(this_val)) return JS_NewBool(ctx, media_element_ended(this_val));
    double dur = SAFE_GET_OR(vid, HTMLVideoElementHandle, duration, 0.0);
    return JS_NewBool(ctx, dur > 0 && SAFE_GET_OR(vid, HTMLVideoElementHandle, current_time, 0.0) >= dur && SAFE_GET_OR(vid, HTMLVideoElementHandle, paused, true));
}

#define DEFINE_VIDEO_BOOL_PROP(name, field) \
    static GCValue js_video_get_##name(JSContextHandle ctx, GCValue this_val) { \
        HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id); \
        if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error"); \
        return JS_NewBool(ctx, SAFE_GET_OR(vid, HTMLVideoElementHandle, field, false)); \
    } \
    static GCValue js_video_set_##name(JSContextHandle ctx, GCValue this_val, GCValue val) { \
        HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id); \
        if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error"); \
        SAFE_SET(vid, HTMLVideoElementHandle, field, JS_ToBool(ctx, val)); \
        return JS_UNDEFINED; \
    }

/* (a boolean attribute, reflected) */
static GCValue video_set_bool_attr(JSContextHandle ctx, GCValue this_val, const char *name, GCValue val) {
    bool on = JS_ToBool(ctx, val);
    GCValue arg[2] = { JS_NewString(ctx, name), JS_NewString(ctx, "") };
    GCValue r = JS_Call(ctx, JS_GetPropertyStr(ctx, this_val, on ? "setAttribute" : "removeAttribute"), this_val, on ? 2 : 1, arg);
    return JS_IsException(r) ? r : JS_UNDEFINED;
}

static GCValue js_video_get_autoplay(JSContextHandle ctx, GCValue this_val) {
    return JS_NewBool(ctx, dom_attr(dom_node_of(this_val), "autoplay") != NULL);
}
static GCValue js_video_set_autoplay(JSContextHandle ctx, GCValue this_val, GCValue val) {
    return video_set_bool_attr(ctx, this_val, "autoplay", val);
}
static GCValue js_video_get_loop(JSContextHandle ctx, GCValue this_val) {
    return JS_NewBool(ctx, dom_attr(dom_node_of(this_val), "loop") != NULL);
}
static GCValue js_video_set_loop(JSContextHandle ctx, GCValue this_val, GCValue val) {
    return video_set_bool_attr(ctx, this_val, "loop", val);
}

static GCValue js_video_get_muted(JSContextHandle ctx, GCValue this_val) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    return JS_NewBool(ctx, media_element_muted(this_val));
}

static GCValue js_video_set_muted(JSContextHandle ctx, GCValue this_val, GCValue val) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    media_element_set_muted(this_val, JS_ToBool(ctx, val));
    return JS_UNDEFINED;
}

static GCValue js_video_get_volume(JSContextHandle ctx, GCValue this_val) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    return JS_NewFloat64(ctx, SAFE_GET_OR(vid, HTMLVideoElementHandle, volume, 1.0));
}

static GCValue js_video_set_volume(JSContextHandle ctx, GCValue this_val, GCValue val) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    double v = 1.0; JS_ToFloat64(ctx, &v, val);
    if (v < 0.0) v = 0.0;
    if (v > 1.0) v = 1.0;
    SAFE_SET(vid, HTMLVideoElementHandle, volume, v);
    media_element_volume_changed(this_val);
    return JS_UNDEFINED;
}

static GCValue js_video_get_playback_rate(JSContextHandle ctx, GCValue this_val) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    return JS_NewFloat64(ctx, SAFE_GET_OR(vid, HTMLVideoElementHandle, playback_rate, 1.0));
}

static GCValue js_video_set_playback_rate(JSContextHandle ctx, GCValue this_val, GCValue val) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    double v = 1.0; JS_ToFloat64(ctx, &v, val);
    SAFE_SET(vid, HTMLVideoElementHandle, playback_rate, v);
    media_element_set_rate(ctx, this_val, v);
    return JS_UNDEFINED;
}

static GCValue js_video_get_default_playback_rate(JSContextHandle ctx, GCValue this_val) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    return JS_NewFloat64(ctx, SAFE_GET_OR(vid, HTMLVideoElementHandle, default_playback_rate, 1.0));
}

static GCValue js_video_set_default_playback_rate(JSContextHandle ctx, GCValue this_val, GCValue val) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");
    double v = 1.0; JS_ToFloat64(ctx, &v, val);
    SAFE_SET(vid, HTMLVideoElementHandle, default_playback_rate, v);
    return JS_UNDEFINED;
}

#define DEFINE_VIDEO_STRING_PROP(name, field) \
    static GCValue js_video_get_##name(JSContextHandle ctx, GCValue this_val) { \
        HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id); \
        if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error"); \
        return JS_NewString(ctx, SAFE_GET_OR(vid, HTMLVideoElementHandle, field, "")); \
    } \
    static GCValue js_video_set_##name(JSContextHandle ctx, GCValue this_val, GCValue val) { \
        HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id); \
        if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error"); \
        const char *s = JS_ToCString(ctx, val); \
        if (s) SAFE_SET_STR(vid, HTMLVideoElementHandle, field, s); \
        return JS_UNDEFINED; \
    }

DEFINE_VIDEO_STRING_PROP(preload, preload)
DEFINE_VIDEO_STRING_PROP(crossOrigin, cross_origin)

static GCValue js_video_get_text_tracks(JSContextHandle ctx, GCValue this_val) {
    (void)this_val;
    return js_video_create_track_list(ctx);
}

static GCValue js_video_get_audio_tracks(JSContextHandle ctx, GCValue this_val) {
    (void)this_val;
    return js_video_create_track_list(ctx);
}

static GCValue js_video_get_video_tracks(JSContextHandle ctx, GCValue this_val) {
    (void)this_val;
    return js_video_create_track_list(ctx);
}

static GCValue js_video_activate(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    HTMLVideoElementHandle vid = JS_GetOpaqueHandle2(ctx, this_val, js_video_class_id);
    if (SAFE_IS_NULL(vid)) return JS_ThrowTypeError(ctx, "VideoElement internal error");

    /* activate() is a non-standard player helper; treat it as a load request. */
    js_video_load(ctx, this_val, 0, NULL);

    /* Add a volumechange listener once. We store the flag on the JS object. */
    GCValue listening = JS_GetPropertyStr(ctx, this_val, "__activate_listening");
    if (!JS_ToBool(ctx, listening)) {
        JS_SetPropertyStr(ctx, this_val, "__activate_listening", JS_TRUE);
        GCValue handler = JS_GetPropertyStr(ctx, this_val, "onvolumechange");
        if (JS_IsFunction(ctx, handler)) {
            /* In a real implementation we'd addEventListener; for now we just
             * remember that activation has registered the listener. */
        }
    }
    return JS_UNDEFINED;
}

const JSCFunctionListEntry js_video_proto_funcs[] = {
    JS_CFUNC_DEF("load", 0, js_video_load),
    JS_CFUNC_DEF("play", 0, js_video_play),
    JS_CFUNC_DEF("pause", 0, js_video_pause),
    JS_CFUNC_DEF("activate", 0, js_video_activate),
    JS_CFUNC_DEF("canPlayType", 1, js_video_can_play_type),
    JS_CGETSET_DEF("textTracks", js_video_get_text_tracks, NULL),
    JS_CGETSET_DEF("audioTracks", js_video_get_audio_tracks, NULL),
    JS_CGETSET_DEF("videoTracks", js_video_get_video_tracks, NULL),
    JS_CGETSET_DEF("src", js_video_get_src, js_video_set_src),
    JS_CGETSET_DEF("currentSrc", js_video_get_current_src, NULL),
    JS_CGETSET_DEF("seeking", js_video_get_seeking, NULL),
    JS_CGETSET_DEF("error", js_video_get_error, NULL),
    JS_CGETSET_DEF("currentTime", js_video_get_current_time, js_video_set_current_time),
    JS_CGETSET_DEF("duration", js_video_get_duration, NULL),
    JS_CGETSET_DEF("paused", js_video_get_paused, NULL),
    JS_CGETSET_DEF("readyState", js_video_get_ready_state, NULL),
    JS_CGETSET_DEF("networkState", js_video_get_network_state, NULL),
    JS_CGETSET_DEF("buffered", js_video_get_buffered, NULL),
    JS_CGETSET_DEF("videoWidth", js_video_get_video_width, NULL),
    JS_CGETSET_DEF("videoHeight", js_video_get_video_height, NULL),
    JS_CGETSET_DEF("played", js_video_get_played, NULL),
    JS_CGETSET_DEF("seekable", js_video_get_seekable, NULL),
    JS_CGETSET_DEF("ended", js_video_get_ended, NULL),
    JS_CGETSET_DEF("autoplay", js_video_get_autoplay, js_video_set_autoplay),
    JS_CGETSET_DEF("loop", js_video_get_loop, js_video_set_loop),
    JS_CGETSET_DEF("muted", js_video_get_muted, js_video_set_muted),
    JS_CGETSET_DEF("volume", js_video_get_volume, js_video_set_volume),
    JS_CGETSET_DEF("playbackRate", js_video_get_playback_rate, js_video_set_playback_rate),
    JS_CGETSET_DEF("defaultPlaybackRate", js_video_get_default_playback_rate, js_video_set_default_playback_rate),
    JS_CGETSET_DEF("preload", js_video_get_preload, js_video_set_preload),
    JS_CGETSET_DEF("crossOrigin", js_video_get_crossOrigin, js_video_set_crossOrigin),
};
const size_t js_video_proto_funcs_count = sizeof(js_video_proto_funcs) / sizeof(js_video_proto_funcs[0]);

// Global fetch implementation

static bool is_http_url(const char *url) {
    if (!url) return false;
    return strncmp(url, "http://", 7) == 0 || strncmp(url, "https://", 8) == 0;
}

static int collect_user_headers(JSContextHandle ctx, GCValue headers_obj,
                                char header_bufs[][2048], const char **headers_out,
                                int max_count) {
    if (!JS_IsObject(headers_obj)) return 0;
    JSPropertyEnum *props = NULL;
    uint32_t prop_count = 0;
    if (JS_GetOwnPropertyNames(ctx, &props, &prop_count, headers_obj,
                               JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) != 0) {
        return 0;
    }
    int count = 0;
    for (uint32_t i = 0; i < prop_count && count < max_count; i++) {
        const char *name = JS_AtomToCString(ctx, props[i].atom);
        if (!name) continue;
        GCValue val = JS_GetProperty(ctx, headers_obj, props[i].atom);
        const char *val_str = JS_ToCString(ctx, val);
        if (val_str) {
            snprintf(header_bufs[count], 2048, "%s: %s", name, val_str);
            headers_out[count] = header_bufs[count];
            count++;
        }
    }
    JS_FreePropertyEnum(ctx, props, prop_count);
    return count;
}

/* ============================================================================
 * CORS helpers
 * ============================================================================ */

static GCValue reject_type_error(JSContextHandle ctx, const char *msg) {
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue typeerror_ctor = JS_GetPropertyStr(ctx, global, "TypeError");
    GCValue err_msg = JS_NewString(ctx, msg);
    GCValue err = JS_Call(ctx, typeerror_ctor, JS_UNDEFINED, 1, &err_msg);
    GCValue promise_ctor = JS_GetPropertyStr(ctx, global, "Promise");
    GCValue reject_fn = JS_GetPropertyStr(ctx, promise_ctor, "reject");
    GCValue args[1] = { err };
    return JS_Call(ctx, reject_fn, promise_ctor, 1, args);
}

static bool js_get_document_origin(JSContextHandle ctx, char *out, size_t out_len) {
    GCValue global = JS_GetGlobalObject(ctx);
    out[0] = '\0';
    /* (an about:blank or srcdoc document: its creator's origin, as the window's origin has it) */
    {
        GCValue lh = JS_GetPropertyStr(ctx, JS_GetPropertyStr(ctx, global, "location"), "protocol");
        const char *lp = JS_IsString(lh) ? JS_ToCString(ctx, lh) : NULL;
        if (lp && !strcmp(lp, "about:")) {
            GCValue doc = JS_GetPropertyStr(ctx, global, "document");
            GCValue bu = JS_IsObject(doc) ? JS_GetPropertyStr(ctx, doc, "baseURI") : JS_UNDEFINED;
            const char *b = JS_IsString(bu) ? JS_ToCString(ctx, bu) : NULL;
            if (b && strncmp(b, "about:", 6) && parse_url_origin(b, out, out_len)) return true;
            GCValue o = JS_GetPropertyStr(ctx, global, "origin");
            const char *os = JS_IsString(o) ? JS_ToCString(ctx, o) : NULL;
            if (os && strcmp(os, "null") && strncmp(os, "about:", 6)) { snprintf(out, out_len, "%s", os); return true; }
        }
        if (JS_IsException(lh)) JS_GetException(ctx);
    }
    GCValue location = JS_GetPropertyStr(ctx, global, "location");
    if (JS_IsObject(location)) {
        GCValue proto_val = JS_GetPropertyStr(ctx, location, "protocol");
        GCValue host_val = JS_GetPropertyStr(ctx, location, "host");
        const char *proto = JS_IsString(proto_val) ? JS_ToCString(ctx, proto_val) : NULL;
        const char *host = JS_IsString(host_val) ? JS_ToCString(ctx, host_val) : NULL;
        if (proto && host) {
            snprintf(out, out_len, "%s//%s", proto, host);
        }
        if (proto) JS_FreeCString(ctx, proto);
        if (host) JS_FreeCString(ctx, host);
    }
    if (out[0] == '\0') {
        strncpy(out, "https://localhost", out_len - 1);
        out[out_len - 1] = '\0';
    }
    return true;
}

static bool parse_url_origin(const char *url, char *out, size_t out_len) {
    if (!url) return false;
    const char *p = url;
    const char *proto_end = strstr(p, "://");
    if (!proto_end) return false;
    char protocol[16];
    size_t proto_len = (size_t)(proto_end - p);
    if (proto_len >= sizeof(protocol)) return false;
    memcpy(protocol, p, proto_len);
    protocol[proto_len] = '\0';

    p = proto_end + 3;
    const char *end = p + strlen(p);
    const char *slash = strchr(p, '/');
    const char *query = strchr(p, '?');
    const char *hash = strchr(p, '#');
    if (slash && slash < end) end = slash;
    if (query && query < end) end = query;
    if (hash && hash < end) end = hash;

    size_t host_len = (size_t)(end - p);
    snprintf(out, out_len, "%s://%.*s", protocol, (int)host_len, p);
    return true;
}

static bool is_same_origin(const char *a, const char *b) {
    return strcasecmp(a, b) == 0;
}

static bool is_cors_safe_method(const char *m) {
    return strcasecmp(m, "GET") == 0 ||
           strcasecmp(m, "HEAD") == 0 ||
           strcasecmp(m, "POST") == 0;
}

static bool is_cors_simple_header_name(const char *name) {
    static const char *simple[] = {
        "Accept", "Accept-Language", "Content-Language", "Content-Type",
        "DPR", "Downlink", "Save-Data", "Viewport-Width", "Width", NULL
    };
    for (int i = 0; simple[i]; i++) {
        if (strcasecmp(name, simple[i]) == 0) return true;
    }
    return false;
}

static bool is_cors_simple_content_type(const char *val) {
    while (*val == ' ' || *val == '\t') val++;
    return strcasecmp(val, "application/x-www-form-urlencoded") == 0 ||
           strcasecmp(val, "multipart/form-data") == 0 ||
           strcasecmp(val, "text/plain") == 0;
}

static void parse_header_name_value(const char *header, char *name, size_t name_len,
                                    char *value, size_t value_len) {
    name[0] = '\0';
    value[0] = '\0';
    const char *colon = strchr(header, ':');
    if (!colon) {
        strncpy(name, header, name_len - 1);
        name[name_len - 1] = '\0';
        return;
    }
    size_t kl = (size_t)(colon - header);
    while (kl > 0 && (header[kl - 1] == ' ' || header[kl - 1] == '\t')) kl--;
    if (kl >= name_len) kl = name_len - 1;
    memcpy(name, header, kl);
    name[kl] = '\0';

    const char *v = colon + 1;
    while (*v == ' ' || *v == '\t') v++;
    strncpy(value, v, value_len - 1);
    value[value_len - 1] = '\0';
}

static bool cors_requires_preflight(const char *method, const char **headers, int header_count) {
    if (!is_cors_safe_method(method)) return true;
    for (int i = 0; i < header_count; i++) {
        char name[128], value[512];
        parse_header_name_value(headers[i], name, sizeof(name), value, sizeof(value));
        if (strcasecmp(name, "Origin") == 0 ||
            strcasecmp(name, "Referer") == 0 ||
            strcasecmp(name, "Cookie") == 0) {
            continue;
        }
        if (!is_cors_simple_header_name(name)) return true;
        if (strcasecmp(name, "Content-Type") == 0 && !is_cors_simple_content_type(value)) {
            return true;
        }
    }
    return false;
}

static bool cors_find_header(const char *headers, const char *name,
                             char *out, size_t out_len) {
    size_t nlen = strlen(name);
    const char *p = headers ? headers : "";
    while (*p) {
        const char *line_end = strchr(p, '\n');
        if (!line_end) line_end = p + strlen(p);
        const char *colon = (const char*)memchr(p, ':', (size_t)(line_end - p));
        if (colon) {
            size_t key_len = (size_t)(colon - p);
            while (key_len > 0 && (p[key_len - 1] == ' ' || p[key_len - 1] == '\t')) key_len--;
            if (key_len == nlen && strncasecmp(p, name, nlen) == 0) {
                const char *v = colon + 1;
                while (v < line_end && (*v == ' ' || *v == '\t')) v++;
                size_t vl = (size_t)(line_end - v);
                while (vl > 0 && (v[vl - 1] == '\r' || v[vl - 1] == '\n' ||
                                  v[vl - 1] == ' ' || v[vl - 1] == '\t')) vl--;
                if (vl >= out_len) vl = out_len - 1;
                memcpy(out, v, vl);
                out[vl] = '\0';
                return true;
            }
        }
        p = line_end;
        if (*p == '\n') p++;
    }
    return false;
}

static bool cors_list_contains(const char *list, const char *token) {
    size_t tlen = strlen(token);
    const char *p = list ? list : "";
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (!*p) break;
        const char *end = p;
        while (*end && *end != ',') end++;
        size_t len = (size_t)(end - p);
        while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t')) len--;
        if (len == tlen && strncasecmp(p, token, tlen) == 0) return true;
        p = end;
        if (*p == ',') p++;
    }
    return false;
}

static bool cors_validate_response_headers(const char *headers, const char *origin,
                                           bool credentials, char *err, size_t err_len) {
    char acao[512];
    if (!cors_find_header(headers, "Access-Control-Allow-Origin", acao, sizeof(acao))) {
        snprintf(err, err_len, "CORS blocked: missing Access-Control-Allow-Origin");
        return false;
    }
    if (strcmp(acao, "*") == 0) {
        if (credentials) {
            snprintf(err, err_len, "CORS blocked: wildcard ACAO with credentials");
            return false;
        }
    } else if (strcasecmp(acao, origin) != 0) {
        snprintf(err, err_len, "CORS blocked: Access-Control-Allow-Origin mismatch");
        return false;
    }
    if (credentials) {
        char acac[64];
        if (!cors_find_header(headers, "Access-Control-Allow-Credentials", acac, sizeof(acac)) ||
            strcasecmp(acac, "true") != 0) {
            snprintf(err, err_len, "CORS blocked: Access-Control-Allow-Credentials missing");
            return false;
        }
    }
    return true;
}

static bool cors_perform_preflight(JSContextHandle ctx, const char *url, const char *method,
                                   const char **headers, int header_count,
                                   const char *origin, bool credentials,
                                   char *err, size_t err_len) {
    char hbuf[24][512];
    const char *ph[24];
    int phc = 0;

    char origin_h[512];
    snprintf(origin_h, sizeof(origin_h), "Origin: %s", origin);
    hbuf[phc][0] = '\0';
    strncpy(hbuf[phc], origin_h, sizeof(hbuf[phc]) - 1);
    ph[phc] = hbuf[phc];
    phc++;

    char acrm[128];
    snprintf(acrm, sizeof(acrm), "Access-Control-Request-Method: %s", method);
    hbuf[phc][0] = '\0';
    strncpy(hbuf[phc], acrm, sizeof(hbuf[phc]) - 1);
    ph[phc] = hbuf[phc];
    phc++;

    char acrh_value[2048];
    acrh_value[0] = '\0';
    bool first_acrh = true;
    for (int i = 0; i < header_count; i++) {
        char name[128], value[512];
        parse_header_name_value(headers[i], name, sizeof(name), value, sizeof(value));
        if (strcasecmp(name, "Origin") == 0 ||
            strcasecmp(name, "Referer") == 0 ||
            strcasecmp(name, "Cookie") == 0 ||
            strcasecmp(name, "Accept") == 0) {
            continue;
        }
        bool needs_listing = false;
        if (!is_cors_simple_header_name(name)) {
            needs_listing = true;
        } else if (strcasecmp(name, "Content-Type") == 0 && !is_cors_simple_content_type(value)) {
            needs_listing = true;
        }
        if (needs_listing) {
            if (!first_acrh) strncat(acrh_value, ", ", sizeof(acrh_value) - strlen(acrh_value) - 1);
            strncat(acrh_value, name, sizeof(acrh_value) - strlen(acrh_value) - 1);
            first_acrh = false;
        }
    }
    char acrh_header[2080];
    if (acrh_value[0]) {
        snprintf(acrh_header, sizeof(acrh_header), "Access-Control-Request-Headers: %s", acrh_value);
        hbuf[phc][0] = '\0';
        strncpy(hbuf[phc], acrh_header, sizeof(hbuf[phc]) - 1);
        ph[phc] = hbuf[phc];
        phc++;
    }

    PlatformHttpBuffer resp = {0};
    int status = 0;
    char ebuf[256] = {0};
    bool ok = platform_http_request(url, "OPTIONS", NULL, 0, ph, phc, &resp, &status, ebuf, sizeof(ebuf));
    if (!ok || status < 200 || status >= 300) {
        snprintf(err, err_len, "CORS preflight failed: %s", ebuf[0] ? ebuf : "network error");
        platform_http_free_buffer(&resp);
        return false;
    }

    if (!cors_validate_response_headers(resp.headers, origin, credentials, err, err_len)) {
        platform_http_free_buffer(&resp);
        return false;
    }

    /* (Fetch, CORS-preflight fetch: a safelisted method needs no listing;
     * "*" allows any method to a request without credentials.) */
    char acam[512];
    if (!cors_find_header(resp.headers, "Access-Control-Allow-Methods", acam, sizeof(acam))) acam[0] = '\0';
    if (!is_cors_safe_method(method) && !cors_list_contains(acam, method) &&
        !(!credentials && cors_list_contains(acam, "*"))) {
        snprintf(err, err_len, "CORS preflight blocked: method %s not allowed", method);
        platform_http_free_buffer(&resp);
        return false;
    }

    if (acrh_value[0]) {
        char acah[1024];
        if (!cors_find_header(resp.headers, "Access-Control-Allow-Headers", acah, sizeof(acah))) {
            snprintf(err, err_len, "CORS preflight blocked: missing Access-Control-Allow-Headers (for %.200s; %.120s)",
                     acrh_value, url);
            platform_http_free_buffer(&resp);
            return false;
        }
        const char *p = acrh_value;
        while (*p) {
            while (*p == ' ' || *p == '\t' || *p == ',') p++;
            if (!*p) break;
            const char *end = p;
            while (*end && *end != ',') end++;
            size_t len = (size_t)(end - p);
            while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t')) len--;
            if (len > 0) {
                char name[128];
                if (len >= sizeof(name)) len = sizeof(name) - 1;
                memcpy(name, p, len);
                name[len] = '\0';
                /* ("*" allows any header but Authorization, without credentials) */
                if (!cors_list_contains(acah, name) &&
                    !(!credentials && cors_list_contains(acah, "*") && strcasecmp(name, "Authorization") != 0)) {
                    snprintf(err, err_len, "CORS preflight blocked: header %s not allowed", name);
                    platform_http_free_buffer(&resp);
                    return false;
                }
            }
            p = end;
            if (*p == ',') p++;
        }
    }

    platform_http_free_buffer(&resp);
    return true;
}


static GCValue create_http_response_text(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)argc; (void)argv;
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue promise_ctor = JS_GetPropertyStr(ctx, global, "Promise");
    GCValue resolve_fn = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
    GCValue body_text = JS_GetPropertyStr(ctx, this_val, "__body_text");
    GCValue args[1] = { body_text };
    return JS_Call(ctx, resolve_fn, promise_ctor, 1, args);
}


static GCValue create_http_response_json(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)argc; (void)argv;
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue promise_ctor = JS_GetPropertyStr(ctx, global, "Promise");
    GCValue resolve_fn = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
    GCValue body_json = JS_GetPropertyStr(ctx, this_val, "__body_json");
    if (JS_IsUndefined(body_json)) body_json = JS_NewObject(ctx);
    GCValue args[1] = { body_json };
    return JS_Call(ctx, resolve_fn, promise_ctor, 1, args);
}


static GCValue create_http_response_arrayBuffer(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)argc; (void)argv;
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue promise_ctor = JS_GetPropertyStr(ctx, global, "Promise");
    GCValue resolve_fn = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
    /* A copy of the body bytes (binary bodies: media segments, protobuf). */
    size_t len = 0;
    const uint8_t *bytes = JS_GetArrayBuffer(ctx, &len, JS_GetPropertyStr(ctx, this_val, "__body_bytes"));
    GCValue ab = bytes ? JS_NewArrayBufferCopy(ctx, bytes, len)
                       : JS_NewArrayBuffer(ctx, NULL, 0, NULL, NULL, false);
    GCValue args[1] = { ab };
    return JS_Call(ctx, resolve_fn, promise_ctor, 1, args);
}

/* response.body: a stream whose reader yields the body as one chunk.  Built
 * by a small script helper (the engine's ReadableStream is not used). */
static GCValue create_http_response_body_stream(JSContextHandle ctx, GCValue bytes)
{
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue make = JS_GetPropertyStr(ctx, global, "__cyber_bodyStream");
    if (!JS_IsFunction(ctx, make)) {
        static const char src[] =
            "(function(ab){var done=false,locked=false;"
            "var s={get locked(){return locked;},"
            " cancel:function(){done=true;return Promise.resolve();},"
            " getReader:function(){locked=true;var r={"
            "  read:function(){if(done||!ab)return Promise.resolve({value:undefined,done:true});"
            "   done=true;return Promise.resolve({value:new Uint8Array(ab.slice(0)),done:false});},"
            "  releaseLock:function(){locked=false;},"
            "  cancel:function(){done=true;return Promise.resolve();},"
            "  closed:Promise.resolve()};return r;}};"
            "return s;})";
        make = JS_Eval(ctx, src, sizeof(src) - 1, "<body-stream>", JS_EVAL_TYPE_GLOBAL);
        if (!JS_IsFunction(ctx, make)) return JS_NULL;
        JS_SetPropertyStr(ctx, global, "__cyber_bodyStream", make);
    }
    GCValue r = JS_Call(ctx, make, JS_UNDEFINED, 1, &bytes);
    return JS_IsException(r) ? JS_NULL : r;
}


static GCValue create_http_response_blob(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)argc; (void)argv;
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue promise_ctor = JS_GetPropertyStr(ctx, global, "Promise");
    GCValue resolve_fn = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
    GCValue blob = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, blob, "size", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, blob, "type", JS_NewString(ctx, ""));
    GCValue args[1] = { blob };
    return JS_Call(ctx, resolve_fn, promise_ctor, 1, args);
}

static GCValue create_http_response(JSContextHandle ctx, const char *url,
                                    const PlatformHttpBuffer *buf, int status,
                                    const char *statusText) {
    GCValue response = JS_NewObject(ctx);
    bool ok = (status >= 200 && status < 300);
    JS_SetPropertyStr(ctx, response, "ok", JS_NewBool(ctx, ok));
    JS_SetPropertyStr(ctx, response, "status", JS_NewInt32(ctx, status));
    JS_SetPropertyStr(ctx, response, "statusText", JS_NewString(ctx, statusText ? statusText : (ok ? "OK" : "Error")));
    JS_SetPropertyStr(ctx, response, "body", JS_NULL);
    JS_SetPropertyStr(ctx, response, "redirected", JS_FALSE);
    JS_SetPropertyStr(ctx, response, "type", JS_NewString(ctx, "basic"));
    JS_SetPropertyStr(ctx, response, "url", JS_NewString(ctx, url ? url : ""));

    GCValue headers_obj = JS_NewObject(ctx);
    if (buf && buf->headers && buf->headers_size > 0) {
        const char *p = buf->headers;
        while (*p) {
            const char *line_end = strchr(p, '\n');
            if (!line_end) line_end = p + strlen(p);
            const char *colon = (const char*)memchr(p, ':', (size_t)(line_end - p));
            if (colon) {
                size_t kl = (size_t)(colon - p);
                while (kl > 0 && (p[kl - 1] == ' ' || p[kl - 1] == '\t')) kl--;
                if (kl > 0 && kl < 128) {
                    char name[128];
                    memcpy(name, p, kl);
                    name[kl] = '\0';
                    const char *v = colon + 1;
                    while (v < line_end && (*v == ' ' || *v == '\t')) v++;
                    size_t vl = (size_t)(line_end - v);
                    while (vl > 0 && (v[vl - 1] == '\r' || v[vl - 1] == '\n' ||
                                      v[vl - 1] == ' ' || v[vl - 1] == '\t')) vl--;
                    if (vl < 2048) {
                        char value[2048];
                        memcpy(value, v, vl);
                        value[vl] = '\0';
                        JS_SetPropertyStr(ctx, headers_obj, name, js_new_isomorphic(ctx, value, strlen(value)));
                    }
                }
            }
            p = line_end;
            if (*p == '\n') p++;
        }
    }
    JS_SetPropertyStr(ctx, response, "headers", headers_obj);

    if (buf && buf->data) {
        GCValue bytes = JS_NewArrayBufferCopy(ctx, (const uint8_t *)buf->data, buf->size);
        JS_SetPropertyStr(ctx, response, "__body_bytes", bytes);
        JS_SetPropertyStr(ctx, response, "body", create_http_response_body_stream(ctx, bytes));
        JS_SetPropertyStr(ctx, response, "__body_text", JS_NewStringLen(ctx, buf->data, buf->size));
        GCValue json_val = JS_ParseJSON(ctx, buf->data, buf->size, "<fetch-response>");
        if (!JS_IsException(json_val)) {
            JS_SetPropertyStr(ctx, response, "__body_json", json_val);
        }
    }

    JS_SetPropertyStr(ctx, response, "text", JS_NewCFunction(ctx, create_http_response_text, "text", 0));

    JS_SetPropertyStr(ctx, response, "json", JS_NewCFunction(ctx, create_http_response_json, "json", 0));

    JS_SetPropertyStr(ctx, response, "arrayBuffer", JS_NewCFunction(ctx, create_http_response_arrayBuffer, "arrayBuffer", 0));

    JS_SetPropertyStr(ctx, response, "blob", JS_NewCFunction(ctx, create_http_response_blob, "blob", 0));

    return response;
}


static GCValue resolve_blob_url_response_text(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue promise_ctor = JS_GetPropertyStr(ctx, global, "Promise");
    GCValue resolve_fn = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
    GCValue body_text = JS_GetPropertyStr(ctx, this_val, "__body_text");
    GCValue args[1] = { body_text };
    return JS_Call(ctx, resolve_fn, promise_ctor, 1, args);
}


static GCValue resolve_blob_url_response_json(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue promise_ctor = JS_GetPropertyStr(ctx, global, "Promise");
    GCValue resolve_fn = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
    GCValue empty = JS_NewObject(ctx);
    GCValue args[1] = { empty };
    return JS_Call(ctx, resolve_fn, promise_ctor, 1, args);
}

static GCValue resolve_blob_url_response(JSContextHandle ctx, const char *url) {
    GCValue global_obj = JS_GetGlobalObject(ctx);
    GCValue registry = JS_GetPropertyStr(ctx, global_obj, "__blobRegistry");
    GCValue result = JS_UNDEFINED;
    if (!JS_IsUndefined(registry) && !JS_IsNull(registry)) {
        GCValue obj = JS_GetPropertyStr(ctx, registry, url);
        if (!JS_IsUndefined(obj) && !JS_IsNull(obj)) {
            GCValue response = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, response, "ok", JS_TRUE);
            JS_SetPropertyStr(ctx, response, "status", JS_NewInt32(ctx, 200));
            JS_SetPropertyStr(ctx, response, "statusText", JS_NewString(ctx, "OK"));
            JS_SetPropertyStr(ctx, response, "headers", JS_NewObject(ctx));
            JS_SetPropertyStr(ctx, response, "body", JS_NULL);
            JS_SetPropertyStr(ctx, response, "redirected", JS_FALSE);
            JS_SetPropertyStr(ctx, response, "type", JS_NewString(ctx, "basic"));
            JS_SetPropertyStr(ctx, response, "url", JS_NewString(ctx, url ? url : ""));
            JS_SetPropertyStr(ctx, response, "__body_text", JS_NewString(ctx, url ? url : ""));
            JS_SetPropertyStr(ctx, response, "text", JS_NewCFunction(ctx, resolve_blob_url_response_text, "text", 0));
            JS_SetPropertyStr(ctx, response, "json", JS_NewCFunction(ctx, resolve_blob_url_response_json, "json", 0));
            GCValue global = JS_GetGlobalObject(ctx);
            GCValue promise_ctor = JS_GetPropertyStr(ctx, global, "Promise");
            GCValue resolve_fn = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
            GCValue args[1] = { response };
            result = JS_Call(ctx, resolve_fn, promise_ctor, 1, args);
        }
    }
    return result;
}


static GCValue create_response_from_data_json(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue promise_ctor = JS_GetPropertyStr(ctx, global, "Promise");
    GCValue resolve_fn = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
    GCValue body_json = JS_GetPropertyStr(ctx, this_val, "__body_json");
    if (JS_IsUndefined(body_json)) {
        body_json = JS_NewObject(ctx);
    }
    GCValue args[1] = { body_json };
    return JS_Call(ctx, resolve_fn, promise_ctor, 1, args);
}


static GCValue create_response_from_data_arrayBuffer(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue promise_ctor = JS_GetPropertyStr(ctx, global, "Promise");
    GCValue resolve_fn = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
    GCValue body_text = JS_GetPropertyStr(ctx, this_val, "__body_text");
    size_t len;
    const char *str = JS_ToCStringLen(ctx, &len, body_text);
    GCValue ab = JS_NewArrayBufferCopy(ctx, (const uint8_t*)str, len);
    GCValue args[1] = { ab };
    return JS_Call(ctx, resolve_fn, promise_ctor, 1, args);
}


static GCValue create_response_from_data_blob(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue promise_ctor = JS_GetPropertyStr(ctx, global, "Promise");
    GCValue resolve_fn = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
    GCValue blob = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, blob, "size", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, blob, "type", JS_NewString(ctx, ""));
    GCValue args[1] = { blob };
    return JS_Call(ctx, resolve_fn, promise_ctor, 1, args);
}

// Helper to create a Response object from HTTP response data
static GCValue create_response_from_data(JSContextHandle ctx, const char *url, const char *data, size_t data_len, int status, const char *statusText) {
    GCValue response = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, response, "ok", JS_NewBool(ctx, status >= 200 && status < 300));
    JS_SetPropertyStr(ctx, response, "status", JS_NewInt32(ctx, status));
    JS_SetPropertyStr(ctx, response, "statusText", JS_NewString(ctx, statusText ? statusText : (status >= 200 && status < 300 ? "OK" : "Error")));
    JS_SetPropertyStr(ctx, response, "headers", JS_NewObject(ctx));
    JS_SetPropertyStr(ctx, response, "body", JS_NULL);
    JS_SetPropertyStr(ctx, response, "redirected", JS_FALSE);
    JS_SetPropertyStr(ctx, response, "type", JS_NewString(ctx, "basic"));
    JS_SetPropertyStr(ctx, response, "url", JS_NewString(ctx, url ? url : ""));
    
    // Store response data
    JS_SetPropertyStr(ctx, response, "__body_text", JS_NewStringLen(ctx, data, data_len));
    
    // Try to parse as JSON
    GCValue json_val = JS_ParseJSON(ctx, data, data_len, "<fetch-response>");
    if (JS_IsException(json_val)) {
        JS_GetException(ctx);   /* not JSON: clear the parse error, it is not fetch()'s */
        json_val = JS_UNDEFINED;
    }
    if (!JS_IsUndefined(json_val)) {
        JS_SetPropertyStr(ctx, response, "__body_json", json_val);
    }
    
    // text() -> Promise.resolve(__body_text)
    JS_SetPropertyStr(ctx, response, "text", JS_NewCFunction(ctx, resolve_blob_url_response_text, "text", 0));
    
    // json() -> Promise.resolve(__body_json or {})
    JS_SetPropertyStr(ctx, response, "json", JS_NewCFunction(ctx, create_response_from_data_json, "json", 0));
    
    // arrayBuffer() -> Promise.resolve(new ArrayBuffer(data_len))
    JS_SetPropertyStr(ctx, response, "arrayBuffer", JS_NewCFunction(ctx, create_response_from_data_arrayBuffer, "arrayBuffer", 0));
    
    // blob() -> Promise.resolve(new Blob([]))
    JS_SetPropertyStr(ctx, response, "blob", JS_NewCFunction(ctx, create_response_from_data_blob, "blob", 0));
    
    return response;
}



static void copy_opt(JSContextHandle ctx, int argc, GCValue *argv, const char *prop, char *buf, size_t buf_len, const char *fallback)
{
    GCValue val = JS_UNDEFINED;
    if (argc > 1 && JS_IsObject(argv[1])) val = JS_GetPropertyStr(ctx, argv[1], prop);
    if ((JS_IsUndefined(val) || JS_IsNull(val)) && argc > 0 && JS_IsObject(argv[0])) {
        val = JS_GetPropertyStr(ctx, argv[0], prop);
    }
    const char *s = JS_IsString(val) ? JS_ToCString(ctx, val) : NULL;
    if (s && s[0]) {
        strncpy(buf, s, buf_len - 1);
        buf[buf_len - 1] = '\0';
        JS_FreeCString(ctx, s);
    } else {
        strncpy(buf, fallback, buf_len - 1);
        buf[buf_len - 1] = '\0';
    }
}


/* The bytes of a request body (NUL-terminated copy, length in *out_len):
 * a string as UTF-8, an ArrayBuffer or a view on one as is, any other
 * object as JSON. */
/* The Content-Type a body brings when the request names none (Fetch,
 * "extract a body"): text for a string, the form type for URLSearchParams,
 * a Blob's own type, none for bytes (an ArrayBuffer or a view of one).
 * Other objects go as JSON here (extract_body), so as application/json. */
static const char *body_default_type(JSContextHandle ctx, GCValue body_val, char *buf, size_t cap)
{
    if (JS_IsUndefined(body_val) || JS_IsNull(body_val)) return NULL;
    if (JS_IsString(body_val)) return "text/plain;charset=UTF-8";
    if (!JS_IsObject(body_val)) return NULL;
    size_t size = 0;
    if (JS_GetArrayBuffer(ctx, &size, body_val)) return NULL;
    GCValue ab = JS_GetPropertyStr(ctx, body_val, "buffer");
    if (JS_IsObject(ab) && JS_GetArrayBuffer(ctx, &size, ab)) return NULL;
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue usp = JS_GetPropertyStr(ctx, global, "URLSearchParams");
    if (JS_IsObject(usp) && JS_IsInstanceOf(ctx, body_val, usp) > 0)
        return "application/x-www-form-urlencoded;charset=UTF-8";
    GCValue blob = JS_GetPropertyStr(ctx, global, "Blob");
    if (JS_IsObject(blob) && JS_IsInstanceOf(ctx, body_val, blob) > 0) {
        const char *t = JS_ToCString(ctx, JS_GetPropertyStr(ctx, body_val, "type"));
        if (!t || !t[0]) return NULL;
        snprintf(buf, cap, "%s", t);
        return buf;
    }
    return "application/json";
}

static char* extract_body(JSContextHandle ctx, GCValue body_val, size_t *out_len)
{
    *out_len = 0;
    if (JS_IsUndefined(body_val) || JS_IsNull(body_val)) return NULL;
    if (JS_IsString(body_val)) {
        size_t len = 0;
        const char *s = JS_ToCStringLen(ctx, &len, body_val);
        if (s) {
            char *buf = (char*)malloc(len + 1);
            if (buf) { memcpy(buf, s, len); buf[len] = '\0'; *out_len = len; }
            return buf;
        }
        return NULL;
    }
    if (JS_IsObject(body_val)) {
        size_t size = 0;
        const uint8_t *bytes = JS_GetArrayBuffer(ctx, &size, body_val);
        if (!bytes) {
            GCValue ab = JS_GetPropertyStr(ctx, body_val, "buffer");
            size_t whole = 0;
            const uint8_t *base = JS_IsObject(ab) ? JS_GetArrayBuffer(ctx, &whole, ab) : NULL;
            int64_t off = 0, len = 0;
            if (base && JS_ToInt64(ctx, &off, JS_GetPropertyStr(ctx, body_val, "byteOffset")) == 0 &&
                JS_ToInt64(ctx, &len, JS_GetPropertyStr(ctx, body_val, "byteLength")) == 0 &&
                off >= 0 && len >= 0 && (uint64_t)(off + len) <= whole) {
                bytes = base + off;
                size = (size_t)len;
            }
        }
        if (bytes) {
            char *buf = (char*)malloc(size + 1);
            if (buf) { memcpy(buf, bytes, size); buf[size] = '\0'; *out_len = size; }
            return buf;
        }
    }
    if (JS_IsObject(body_val)) {
        GCValue json_str = JS_JSONStringify(ctx, body_val, JS_UNDEFINED, JS_UNDEFINED);
        if (!JS_IsException(json_str) && JS_IsString(json_str)) {
            const char *s = JS_ToCString(ctx, json_str);
            if (s) {
                size_t len = strlen(s);
                char *buf = (char*)malloc(len + 1);
                if (buf) { memcpy(buf, s, len + 1); *out_len = len; }
                return buf;
            }
        }
        const char *s = JS_ToCString(ctx, body_val);
        if (s) {
            size_t len = strlen(s);
            char *buf = (char*)malloc(len + 1);
            if (buf) { memcpy(buf, s, len + 1); *out_len = len; }
            return buf;
        }
    }
    return NULL;
}


static GCValue js_fetch_text(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue promise_ctor = JS_GetPropertyStr(ctx, global, "Promise");
    GCValue resolve_fn = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
    GCValue empty_str = JS_NewString(ctx, "");
    GCValue args[1] = { empty_str };
    return JS_Call(ctx, resolve_fn, promise_ctor, 1, args);
}


static GCValue js_fetch_json(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue promise_ctor = JS_GetPropertyStr(ctx, global, "Promise");
    GCValue resolve_fn = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
    GCValue empty_obj = JS_NewObject(ctx);
    GCValue args[1] = { empty_obj };
    return JS_Call(ctx, resolve_fn, promise_ctor, 1, args);
}


static GCValue js_fetch_arrayBuffer(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue promise_ctor = JS_GetPropertyStr(ctx, global, "Promise");
    GCValue resolve_fn = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
    GCValue ab = JS_NewArrayBuffer(ctx, NULL, 0, NULL, NULL, false);
    GCValue args[1] = { ab };
    return JS_Call(ctx, resolve_fn, promise_ctor, 1, args);
}

/* ============================================================================
 * Asynchronous fetch(): each network request runs on its own worker thread so
 * page scripts keep running while it is in flight (fetch used to block the JS
 * thread for the whole round trip).  The main thread settles the promise in
 * js_quickjs_net_poll(), called at the top of every event-loop turn.
 * CYBER_SYNC_FETCH=1 runs the request inline instead.
 * ============================================================================ */

typedef struct NetReq {
    struct NetReq *next;
    /* Request (owned copies; the worker reads them). */
    char *url, *method, *body;
    size_t body_len;
    char **headers;
    int nheaders;
    /* Response (written by the worker). */
    PlatformHttpBuffer resp;
    int status;
    bool ok;
    char err[256];
    /* Settling (main thread only): a promise, or `done` (js_quickjs_net_get). */
    GCValue resolve, reject;
    bool cors_check, credentials_include;
    bool frame_doc;             /* (a navigation's request: a frame's document, as frame_api.c's are) */
    bool preflight;             /* send a CORS preflight first (worker) */
    bool preflight_failed;      /* it failed: err says why */
    char origin[512];
    JsNetDoneFn done;
    void *done_user;
    bool background;    /* not in g_net_inflight */
    unsigned gen;       /* g_net_gen when it started */
    bool raw;           /* __cyberHttp's: one hop, settled with a plain record */
    /* (opts.stream: fetch()'s body as it comes.  The network process sends a cors read's pieces (NT_PART) once its
     * headers pass; they are kept here (under g_net_mutex) and handed to the page by its poll: the record resolved at
     * the first, then stream(0, ArrayBuffer) for each, stream(1) at the end, stream(2, message) on an error) */
    bool stream;
    GCValue stream_fn;
    bool queued;                /* in g_net_parts */
    struct NetReq *pnext;
    char *sbuf;                 /* pieces not yet handed over */
    size_t sbuf_n, sbuf_cap;
    char *shead;                /* the first piece's header block */
    size_t shead_n;
    bool head_given;            /* (main thread) the record resolved with a stream */
    size_t delivered;           /* (main thread) bytes handed to the page */
    uint64_t t_start_ns, t_first_ns;   /* (CYBER_FETCH_TIMING: started, first piece or reply on its thread) */
} NetReq;
/* CYBER_FETCH_TIMING=1: per request, start -> first bytes (network) -> handed to the page (its thread busy) */
static int fetch_timing_on(void) { static int on = -1; if (on < 0) on = getenv("CYBER_FETCH_TIMING") ? 1 : 0; return on; }
extern uint64_t gc_os_now_ns(void);
static void fetch_timing_log(NetReq *r, const char *what) {
    if (!fetch_timing_on() || !r->t_start_ns) return;
    uint64_t now = gc_os_now_ns();
    uint64_t first = r->t_first_ns ? r->t_first_ns : now;
    size_t ul = strcspn(r->url, "?");
    if (ul > 90) ul = 90;
    fprintf(stderr, "[fetch-t] %s %.0f ms net, %.0f ms waiting for the page: %.*s\n", what, (double)(first - r->t_start_ns) / 1e6,
            (double)(now - first) / 1e6, (int)ul, r->url);
    r->t_start_ns = 0;
}

static pthread_mutex_t g_net_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_net_cond = PTHREAD_COND_INITIALIZER;
static NetReq *g_net_done;          /* finished, waiting to be settled */
static NetReq *g_net_parts;         /* with body pieces waiting to be handed over (NetReq.stream) */
static int g_net_inflight;          /* started and not yet settled */
static unsigned g_net_gen;          /* the document (js_quickjs_net_forget) */

static void net_req_free(NetReq *r)
{
    if (!r) return;
    free(r->url);
    free(r->method);
    free(r->body);
    for (int i = 0; i < r->nheaders; i++) free(r->headers[i]);
    free(r->headers);
    platform_http_free_buffer(&r->resp);
    free(r->sbuf);
    free(r->shead);
    free(r);
}

/* (a piece of a streamed fetch's body, on its request's thread: kept for the page's poll) */
static void net_req_part(void *user, const char *data, size_t len) {
    NetReq *r = (NetReq *)user;
    if (!len) return;
    extern const char *http_last_headers(size_t *n);
    pthread_mutex_lock(&g_net_mutex);
    if (!r->t_first_ns && fetch_timing_on()) r->t_first_ns = gc_os_now_ns();
    if (!r->shead) {
        size_t hn = 0;
        const char *h = http_last_headers(&hn);
        r->shead = (char *)malloc(hn + 1);
        if (r->shead) { if (h && hn) memcpy(r->shead, h, hn); else hn = 0; r->shead[hn] = 0; r->shead_n = hn; }
    }
    if (r->sbuf_n + len > r->sbuf_cap) {
        size_t nc = r->sbuf_cap ? r->sbuf_cap : 65536;
        while (nc < r->sbuf_n + len) nc *= 2;
        char *nb = (char *)realloc(r->sbuf, nc);
        if (!nb) { pthread_mutex_unlock(&g_net_mutex); return; }   /* (the reply has it all: given at the end) */
        r->sbuf = nb;
        r->sbuf_cap = nc;
    }
    memcpy(r->sbuf + r->sbuf_n, data, len);
    r->sbuf_n += len;
    if (!r->queued) { r->queued = true; r->pnext = g_net_parts; g_net_parts = r; }
    pthread_cond_broadcast(&g_net_cond);
    pthread_mutex_unlock(&g_net_mutex);
}

static NetReq *net_req_new(const char *url, const char *method, const char *body, size_t body_len,
                           const char **headers, int nheaders)
{
    NetReq *r = calloc(1, sizeof(*r));
    if (r) r->gen = g_net_gen;
    if (!r) return NULL;
    r->url = strdup(url);
    r->method = strdup(method);
    if (body && body_len) {
        r->body = malloc(body_len + 1);
        if (r->body) { memcpy(r->body, body, body_len); r->body[body_len] = '\0'; r->body_len = body_len; }
    }
    r->headers = calloc((size_t)(nheaders ? nheaders : 1), sizeof(char *));
    for (int i = 0; r->headers && i < nheaders; i++) r->headers[r->nheaders++] = strdup(headers[i]);
    if (!r->url || !r->method || !r->headers || (body && body_len && !r->body)) { net_req_free(r); return NULL; }
    r->resolve = r->reject = JS_UNDEFINED;
    return r;
}

static void net_req_run(NetReq *r)
{
    /* (a data: URL: its own bytes, no network) */
    if (r->url && url_is_data_url(r->url) && !strcmp(r->method, "GET")) {
        size_t n = 0;
        uint8_t *d = data_url_decode(r->url, &n);
        if (!d) { r->ok = false; r->status = 0; snprintf(r->err, sizeof(r->err), "bad data: URL"); return; }
        r->resp.data = (char *)d;
        r->resp.size = n;
        const char *m = r->url + 5, *e = m;
        while (*e && *e != ',' && *e != ';') e++;
        char hb[256];
        int hl = snprintf(hb, sizeof hb, "HTTP/1.1 200 OK\r\nContent-Type: %.*s\r\n\r\n", (int)(e - m < 200 ? e - m : 200), m);
        r->resp.headers = (char *)malloc((size_t)hl + 1);
        if (r->resp.headers) { memcpy(r->resp.headers, hb, (size_t)hl + 1); r->resp.headers_size = (size_t)hl; }
        r->ok = true;
        r->status = 200;
        return;
    }
    /* What the network process needs for CORS and ORB (it checks them
     * itself): cors across origins, and the requesting document. */
    HttpRequestContext was;
    http_request_context_get(&was);
    http_request_context_set(r->frame_doc ? HTTP_MODE_FRAME : r->cors_check ? HTTP_MODE_CORS : HTTP_MODE_NO_CORS, r->origin);
    /* The preflight runs here too, off the main thread: it is a network
     * round trip like the request. */
    if (r->preflight &&
        !cors_perform_preflight(GC_HANDLE_NULL, r->url, r->method, (const char **)r->headers, r->nheaders,
                                r->origin, r->credentials_include, r->err, sizeof(r->err))) {
        r->preflight_failed = true;
        r->ok = false;
        http_request_context_set(was.mode, was.initiator);
        return;
    }
    void *sfn_ = NULL, *sus_ = NULL;
    if (r->stream) {
        extern void http_body_observer_pause(void **saved_fn, void **saved_user);
        extern void http_body_observer_resume(void *saved_fn, void *saved_user);
        http_body_observer_pause(&sfn_, &sus_);
        http_body_observer_resume((void *)net_req_part, r);
    }
    r->ok = platform_http_request(r->url, r->method, r->body, r->body_len,
                                  (const char **)r->headers, (size_t)r->nheaders,
                                  &r->resp, &r->status, r->err, sizeof(r->err));
    if (r->stream) {
        extern void http_body_observer_resume(void *saved_fn, void *saved_user);
        http_body_observer_resume(sfn_, sus_);
    }
    http_request_context_set(was.mode, was.initiator);
}

static void *net_req_thread(void *arg)
{
    NetReq *r = arg;
    static int log = -1;
    if (log < 0) log = cyber_getenv("CYBER_LOOP_LOG") ? 1 : 0;
    unsigned long long t0 = log ? platform_get_time_ms() : 0;
    net_req_run(r);
    if (!r->t_first_ns && fetch_timing_on()) r->t_first_ns = gc_os_now_ns();
    if (log)
        fprintf(stderr, "[net] %s %.160s: %llu ms, status %d\n", r->method, r->url,
                platform_get_time_ms() - t0, r->status);
    pthread_mutex_lock(&g_net_mutex);
    r->next = g_net_done;
    g_net_done = r;
    pthread_cond_broadcast(&g_net_cond);
    pthread_mutex_unlock(&g_net_mutex);
    return NULL;
}

static void net_root(GCValue v, bool add)
{
    if (!GC_IS_REFERENCE(v)) return;
    GCHandle h = GC_VALUE_GET_HANDLE(v);
    if (h == GC_HANDLE_NULL) return;
    if (add) gc_add_root(h); else gc_remove_root(h);
}

static GCValue net_type_error(JSContextHandle ctx, const char *msg)
{
    GCValue ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "TypeError");
    GCValue m = JS_NewString(ctx, msg);
    return JS_Call(ctx, ctor, JS_UNDEFINED, 1, &m);
}

/* Settle one finished request's promise (main thread). */
static void net_req_settle(JSContextHandle ctx, NetReq *r)
{
    fetch_timing_log(r, "whole");
    if (r->resp.headers && http_headers_set_cookie(r->resp.headers, r->resp.headers_size)) http_doc_cookies_changed();
    if (r->done) {
        r->done(ctx, r->done_user, r->url, r->ok, r->status, &r->resp, r->err);
        return;
    }
    GCValue value;
    bool ok = false;
    if (r->raw && r->head_given) {
        /* (its record went with the first piece: the rest of the body, then the end, or the error) */
        bool fine = r->ok && r->status >= 200 && r->status < 300 && r->resp.data;
        if (fine && r->resp.size > r->delivered) {
            GCValue a[2] = { JS_NewInt32(ctx, 0), JS_NewArrayBufferCopy(ctx, (const uint8_t *)r->resp.data + r->delivered, r->resp.size - r->delivered) };
            JS_Call(ctx, r->stream_fn, JS_UNDEFINED, 2, a);
            r->delivered = r->resp.size;
        }
        GCValue a[2] = { JS_NewInt32(ctx, fine ? 1 : 2), JS_NewString(ctx, fine ? "" : r->err[0] ? r->err : "network error") };
        JS_Call(ctx, r->stream_fn, JS_UNDEFINED, 2, a);
        net_root(r->stream_fn, false);
        net_root(r->resolve, false);
        net_root(r->reject, false);
        return;
    }
    if (r->stream) net_root(r->stream_fn, false);
    if (r->raw) {
        /* (any answer at all: the record; else a network error) */
        if (r->status >= 100 && r->status < 1000 && (r->ok || r->resp.headers)) {
            value = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, value, "status", JS_NewInt32(ctx, r->status));
            JS_SetPropertyStr(ctx, value, "url", JS_NewString(ctx, r->url));
            JS_SetPropertyStr(ctx, value, "head",
                              JS_NewArrayBufferCopy(ctx, (const uint8_t *)(r->resp.headers ? r->resp.headers : ""), r->resp.headers ? r->resp.headers_size : 0));
            JS_SetPropertyStr(ctx, value, "body",
                              JS_NewArrayBufferCopy(ctx, (const uint8_t *)(r->resp.data ? r->resp.data : ""), r->resp.data ? r->resp.size : 0));
            ok = true;
        } else {
            value = net_type_error(ctx, r->err[0] ? r->err : "Failed to fetch");
        }
        JS_Call(ctx, ok ? r->resolve : r->reject, JS_UNDEFINED, 1, &value);
        net_root(r->resolve, false);
        net_root(r->reject, false);
        return;
    }
    if (r->preflight_failed) {
        platform_log(LOG_LEVEL_WARN, "js_fetch", "CORS preflight failed: %s", r->err);
        value = net_type_error(ctx, r->err);
    } else if ((r->ok && r->resp.data && r->status >= 200 && r->status < 300) || (r->status >= 100 && r->status < 1000)) {
        /* (any status the server answered with: a response, its ok false when not 2xx; only a network error rejects, Fetch 4.x) */
        char cors_err[256] = {0};
        if (r->cors_check &&
            !cors_validate_response_headers(r->resp.headers, r->origin, r->credentials_include,
                                            cors_err, sizeof(cors_err))) {
            platform_log(LOG_LEVEL_WARN, "js_fetch", "%s", cors_err);
            value = net_type_error(ctx, cors_err);
        } else {
            /* (its reason phrase, from the status line) */
            char reason[64] = "";
            const char *h = r->resp.headers;
            if (h && !strncmp(h, "HTTP/", 5)) {
                const char *sp = strchr(h, ' ');
                if (sp) sp = strchr(sp + 1, ' ');
                if (sp) {
                    sp++;
                    size_t l = 0;
                    while (sp[l] && sp[l] != '\r' && sp[l] != '\n' && l + 1 < sizeof reason) { reason[l] = sp[l]; l++; }
                    reason[l] = 0;
                }
            }
            if (!reason[0] && r->status >= 200 && r->status < 300) snprintf(reason, sizeof reason, "OK");
            value = create_http_response(ctx, r->url, &r->resp, r->status, reason);
            ok = true;
        }
    } else {
        platform_log(LOG_LEVEL_WARN, "js_fetch", "Generic request failed for %s %s: HTTP %d / %s",
                     r->method, r->url, r->status, r->err[0] ? r->err : "unknown");
        value = net_type_error(ctx, r->err[0] ? r->err : "Network request failed");
    }
    JS_Call(ctx, ok ? r->resolve : r->reject, JS_UNDEFINED, 1, &value);
    net_root(r->resolve, false);
    net_root(r->reject, false);
}

/* Start `r` and return the promise it will settle.  Takes ownership of r. */
static GCValue net_req_start(JSContextHandle ctx, NetReq *r)
{
    GCValue funcs[2] = { GC_UNDEFINED_INIT, GC_UNDEFINED_INIT };
    GCValue promise = JS_NewPromiseCapability(ctx, funcs);
    if (JS_IsException(promise)) { net_req_free(r); return promise; }
    r->resolve = funcs[0];
    r->reject = funcs[1];
    net_root(r->resolve, true);
    net_root(r->reject, true);

    static int sync = -1;
    if (sync < 0) {
        const char *e = cyber_getenv("CYBER_SYNC_FETCH");
        sync = e && e[0] == '1';
    }
    pthread_t th;
    if (fetch_timing_on()) r->t_start_ns = gc_os_now_ns();
    pthread_mutex_lock(&g_net_mutex);
    g_net_inflight++;
    pthread_mutex_unlock(&g_net_mutex);
    if (sync || pthread_create(&th, NULL, net_req_thread, r) != 0) {
        net_req_thread(r);          /* inline: settled on the next poll */
    } else {
        pthread_detach(th);
    }
    return promise;
}

static bool net_get(const char *url, JsNetDoneFn done, void *user, bool background)
{
    NetReq *r = net_req_new(url, "GET", NULL, 0, NULL, 0);
    if (!r) return false;
    r->done = done;
    r->done_user = user;
    r->background = background;
    static int sync = -1;
    if (sync < 0) {
        const char *e = cyber_getenv("CYBER_SYNC_FETCH");
        sync = e && e[0] == '1';
    }
    pthread_t th;
    if (!background) {
        pthread_mutex_lock(&g_net_mutex);
        g_net_inflight++;
        pthread_mutex_unlock(&g_net_mutex);
    }
    if (sync || pthread_create(&th, NULL, net_req_thread, r) != 0) {
        net_req_thread(r);          /* inline: settled on the next poll */
    } else {
        pthread_detach(th);
    }
    return true;
}

bool js_quickjs_net_get(const char *url, JsNetDoneFn done, void *user) { return net_get(url, done, user, false); }
bool js_quickjs_net_get_background(const char *url, JsNetDoneFn done, void *user) { return net_get(url, done, user, true); }

/* One HTTP request run here and now, on the calling thread: a worker thread's fetch or importScripts
 * (browser/worker_thread.c).  Redirects are followed; any status the server answered with is an answer (*status,
 * the raw head, the body, *final_url the last hop), else false with err.  mode 1: a cors read the network process
 * checks; origin: the requesting one.  The caller frees *head and *body. */
bool js_quickjs_http_run(const char *url, const char *method, const char *body, size_t body_len,
                         const char **headers, int nheaders, int mode, const char *origin,
                         int *status, char **head, size_t *head_len, char **resp, size_t *resp_len,
                         char *final_url, size_t final_cap, char *err, size_t err_cap)
{
    *status = 0; *head = NULL; *head_len = 0; *resp = NULL; *resp_len = 0;
    if (final_cap) final_url[0] = 0;
    if (err_cap) err[0] = 0;
    const char *hs[64];
    int nh = 0;
    for (int i = 0; i < nheaders && nh < 62; i++) hs[nh++] = headers[i];
    hs[nh++] = "X-Cyber-Flags: keep-errors";
    NetReq *r = net_req_new(url, method, body, body_len, hs, nh);
    if (!r) { if (err_cap) snprintf(err, err_cap, "out of memory"); return false; }
    r->cors_check = mode == 1;
    snprintf(r->origin, sizeof r->origin, "%s", origin ? origin : "");
    http_set_last_url("");
    net_req_run(r);
    bool ok = r->status >= 100 && r->status < 1000 && (r->ok || r->resp.headers);
    if (ok) {
        *status = r->status;
        *head = r->resp.headers; *head_len = r->resp.headers ? r->resp.headers_size : 0;
        *resp = r->resp.data; *resp_len = r->resp.data ? r->resp.size : 0;
        r->resp.headers = NULL; r->resp.data = NULL;
        const char *fin = http_last_url();
        if (final_cap) snprintf(final_url, final_cap, "%s", fin && fin[0] ? fin : url);
        if (*head && http_headers_set_cookie(*head, *head_len)) http_doc_cookies_changed();
    } else if (err_cap) snprintf(err, err_cap, "%s", r->err[0] ? r->err : "Failed to fetch");
    net_req_free(r);
    return ok;
}

int js_quickjs_network_pending(void)
{
    pthread_mutex_lock(&g_net_mutex);
    int n = g_net_inflight;
    pthread_mutex_unlock(&g_net_mutex);
    extern int frame_api_fetches_pending(void);
    return n + dom_pending_stylesheet_loads() + http_ws_pending() + frame_api_fetches_pending();
}

/* The heap is about to go: requests still out are left to finish unheard. */
void js_quickjs_net_forget(void) {
    pthread_mutex_lock(&g_net_mutex);
    g_net_gen++;
    g_net_inflight = 0;     /* (what the last document left out isn't this one's to wait for) */
    pthread_mutex_unlock(&g_net_mutex);
}

/* (a streamed request's pieces that came: its record at the first (main thread)) */
static void net_req_give(JSContextHandle ctx, NetReq *r, char *buf, size_t n, char *head, size_t head_n)
{
    if (!r->head_given) {
        fetch_timing_log(r, "stream");
        int st = 200;
        if (head && head_n > 9 && !strncmp(head, "HTTP/", 5)) { const char *sp = strchr(head, ' '); if (sp) st = atoi(sp + 1); }
        GCValue value = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, value, "status", JS_NewInt32(ctx, st));
        JS_SetPropertyStr(ctx, value, "url", JS_NewString(ctx, r->url));
        JS_SetPropertyStr(ctx, value, "head", JS_NewArrayBufferCopy(ctx, (const uint8_t *)(head ? head : ""), head ? head_n : 0));
        JS_SetPropertyStr(ctx, value, "body", JS_NewArrayBufferCopy(ctx, (const uint8_t *)"", 0));
        JS_SetPropertyStr(ctx, value, "streamed", JS_TRUE);
        r->head_given = true;
        JS_Call(ctx, r->resolve, JS_UNDEFINED, 1, &value);
    }
    if (n) {
        GCValue a[2] = { JS_NewInt32(ctx, 0), JS_NewArrayBufferCopy(ctx, (const uint8_t *)buf, n) };
        JS_Call(ctx, r->stream_fn, JS_UNDEFINED, 2, a);
        r->delivered += n;
    }
}

int js_quickjs_net_poll(JSContextHandle ctx)
{
    pthread_mutex_lock(&g_net_mutex);
    NetReq *list = g_net_done;
    g_net_done = NULL;
    /* (taken with the finished ones: a finished request's pieces all came before it finished, on its thread) */
    NetReq *pl = g_net_parts;
    g_net_parts = NULL;
    typedef struct { NetReq *r; char *buf; size_t n; char *head; size_t head_n; } Give;
    Give gv[64];
    int ng = 0;
    for (NetReq *r = pl; r; r = r->pnext) {
        r->queued = false;
        if (ng < 64) {
            gv[ng].r = r; gv[ng].buf = r->sbuf; gv[ng].n = r->sbuf_n;
            gv[ng].head = r->head_given ? NULL : r->shead; gv[ng].head_n = r->shead_n;
            r->sbuf = NULL; r->sbuf_n = r->sbuf_cap = 0;
            ng++;
        }   /* (more than 64 at once: the rest come with the reply's whole body) */
    }
    pthread_mutex_unlock(&g_net_mutex);
    for (int i = 0; i < ng; i++) {
        if (gv[i].r->gen == g_net_gen) net_req_give(ctx, gv[i].r, gv[i].buf, gv[i].n, gv[i].head, gv[i].head_n);
        free(gv[i].buf);
    }
    if (!list) return ng;
    /* Settle in start order (the list is newest first). */
    NetReq *rev = NULL;
    while (list) { NetReq *n = list->next; list->next = rev; rev = list; list = n; }
    int count = 0;
    while (rev) {
        NetReq *n = rev->next;
        /* (one of a document gone: its promise and callbacks went with its heap) */
        if (rev->gen == g_net_gen) net_req_settle(ctx, rev);
        /* (read before it is freed: the segment heap may have handed its page back) */
        bool counted = !rev->background;
        unsigned gen = rev->gen;
        net_req_free(rev);
        pthread_mutex_lock(&g_net_mutex);
        if (counted && gen == g_net_gen) g_net_inflight--;
        pthread_mutex_unlock(&g_net_mutex);
        count++;
        rev = n;
    }
    return count;
}

/* (a finished request or a streamed piece waiting to be handed to the page) */
bool js_quickjs_net_ready(void)
{
    pthread_mutex_lock(&g_net_mutex);
    bool r = g_net_done != NULL || g_net_parts != NULL;
    pthread_mutex_unlock(&g_net_mutex);
    return r;
}

void js_quickjs_net_wait(unsigned int ms)
{
    pthread_mutex_lock(&g_net_mutex);
    if (!g_net_done && !g_net_parts && g_net_inflight > 0) {
#ifdef _WIN32
        SleepConditionVariableSRW(&g_net_cond, &g_net_mutex, (DWORD)ms, 0);
#else
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += ms / 1000;
        ts.tv_nsec += (long)(ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&g_net_cond, &g_net_mutex, &ts);
#endif
    }
    pthread_mutex_unlock(&g_net_mutex);
}

bool js_quickjs_net_wait_all(unsigned int ms)
{
    unsigned long long deadline = platform_get_time_ms() + ms;
    pthread_mutex_lock(&g_net_mutex);
    for (;;) {
        int done = 0;
        for (NetReq *r = g_net_done; r; r = r->next)
            done++;
        unsigned long long now = platform_get_time_ms();
        if (done >= g_net_inflight || now >= deadline) {
            pthread_mutex_unlock(&g_net_mutex);
            return done >= g_net_inflight;
        }
#ifdef _WIN32
        SleepConditionVariableSRW(&g_net_cond, &g_net_mutex, (DWORD)(deadline - now), 0);
#else
        pthread_mutex_unlock(&g_net_mutex);
        platform_sleep_ms(1);
        pthread_mutex_lock(&g_net_mutex);
#endif
    }
}

/* __cyberHttp(url, method, headers, body, opts): one HTTP request, for browser/fetch.js (which is Fetch: redirects,
 * CORS, preflights, the Request and Response objects).  headers: ["Name: value", ...]; body: an ArrayBuffer or
 * view, or null; opts: { cors: the network process checks it as a cors read, origin: the requesting origin }.
 * Redirects are not followed and every status is an answer: a promise of { status, url, headers (the raw head),
 * body (ArrayBuffer) }, rejected (TypeError) for a network error. */
GCValue js_cyber_http(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 2) return reject_type_error(ctx, "__cyberHttp: arguments");
    const char *url = JS_ToCString(ctx, argv[0]);
    const char *method = JS_ToCString(ctx, argv[1]);
    if (!url || !method) return reject_type_error(ctx, "__cyberHttp: arguments");
    record_captured_url(url);
    enum { MAXH = 60 };
    const char *hs[MAXH + 2];
    char *own[MAXH];
    int nh = 0;
    if (argc > 2 && JS_IsObject(argv[2])) {
        GCValue lenv = JS_GetPropertyStr(ctx, argv[2], "length");
        int32_t n = 0;
        JS_ToInt32(ctx, &n, lenv);
        for (int32_t i = 0; i < n && nh < MAXH; i++) {
            const char *h = JS_ToCString(ctx, JS_GetPropertyUint32(ctx, argv[2], (uint32_t)i));
            if (!h) continue;
            /* (a ByteString: each character one byte, here UTF-8 that is taken back to them) */
            size_t hl = strlen(h);
            own[nh] = malloc(hl + 1);
            if (own[nh]) {
                size_t o = 0;
                for (size_t k = 0; k < hl; k++) {
                    unsigned char ch = (unsigned char)h[k];
                    if ((ch == 0xC2 || ch == 0xC3) && k + 1 < hl && ((unsigned char)h[k + 1] & 0xC0) == 0x80) {
                        own[nh][o++] = (char)(((ch & 0x03) << 6) | ((unsigned char)h[k + 1] & 0x3F));
                        k++;
                    } else own[nh][o++] = (char)ch;
                }
                own[nh][o] = 0;
            }
            JS_FreeCString(ctx, h);
            if (own[nh]) { hs[nh] = own[nh]; nh++; }
        }
    }
    static const char flags[] = "X-Cyber-Flags: manual-redirect, keep-errors";
    hs[nh] = flags;
    size_t blen = 0;
    const uint8_t *bytes = NULL;
    if (argc > 3 && JS_IsObject(argv[3])) {
        bytes = JS_GetArrayBuffer(ctx, &blen, argv[3]);
        if (!bytes) {
            /* (not an ArrayBuffer: the TypeError that left pending, cleared; it made a later step of the page's fail) */
            JS_GetException(ctx);
            size_t off = 0, l = 0, el = 0;
            GCValue ab = JS_GetTypedArrayBuffer(ctx, argv[3], &off, &l, &el);
            if (!JS_IsException(ab)) {
                size_t all = 0;
                const uint8_t *p = JS_GetArrayBuffer(ctx, &all, ab);
                if (p && off + l <= all) { bytes = p + off; blen = l; }
            } else JS_GetException(ctx);
        }
    }
    /* (opts.stream, a function: the body as it comes, NetReq.stream; X-Cyber-Stream asks the network process) */
    GCValue sfn = argc > 4 && JS_IsObject(argv[4]) ? JS_GetPropertyStr(ctx, argv[4], "stream") : JS_UNDEFINED;
    bool want_stream = JS_IsFunction(ctx, sfn) && !(argc > 4 && JS_IsObject(argv[4]) && JS_ToBool(ctx, JS_GetPropertyStr(ctx, argv[4], "sync")) > 0);
    static int stream_env = -1;
    if (stream_env < 0) { const char *e_ = cyber_getenv("CYBER_FETCH_STREAM"); stream_env = !(e_ && e_[0] == '0'); }
    if (!stream_env) want_stream = false;
    static const char sflag[] = "X-Cyber-Stream: 1";
    int nall = nh + 1;
    if (want_stream) hs[nall++] = sflag;
    NetReq *req = net_req_new(url, method, (const char *)bytes, blen, hs, nall);
    for (int i = 0; i < nh; i++) free(own[i]);
    if (!req) return reject_type_error(ctx, "Failed to fetch");
    req->raw = true;
    req->stream_fn = JS_UNDEFINED;
    if (want_stream) { req->stream = true; req->stream_fn = sfn; net_root(sfn, true); }
    if (argc > 4 && JS_IsObject(argv[4])) {
        req->cors_check = JS_ToBool(ctx, JS_GetPropertyStr(ctx, argv[4], "cors"));
        req->frame_doc = JS_ToBool(ctx, JS_GetPropertyStr(ctx, argv[4], "frame")) > 0;
        const char *o = JS_ToCString(ctx, JS_GetPropertyStr(ctx, argv[4], "origin"));
        if (o) { snprintf(req->origin, sizeof(req->origin), "%s", o); JS_FreeCString(ctx, o); }
    }
    if (!req->origin[0]) js_get_document_origin(ctx, req->origin, sizeof(req->origin));
    /* (opts.sync: here and now, for a synchronous XMLHttpRequest: the record, or a TypeError thrown) */
    if (argc > 4 && JS_IsObject(argv[4]) && JS_ToBool(ctx, JS_GetPropertyStr(ctx, argv[4], "sync")) > 0) {
        net_req_run(req);
        GCValue value;
        if (req->status >= 100 && req->status < 1000 && (req->ok || req->resp.headers)) {
            value = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, value, "status", JS_NewInt32(ctx, req->status));
            JS_SetPropertyStr(ctx, value, "url", JS_NewString(ctx, req->url));
            JS_SetPropertyStr(ctx, value, "head",
                              JS_NewArrayBufferCopy(ctx, (const uint8_t *)(req->resp.headers ? req->resp.headers : ""), req->resp.headers ? req->resp.headers_size : 0));
            JS_SetPropertyStr(ctx, value, "body",
                              JS_NewArrayBufferCopy(ctx, (const uint8_t *)(req->resp.data ? req->resp.data : ""), req->resp.data ? req->resp.size : 0));
            net_req_free(req);
            return value;
        }
        char msg[300];
        snprintf(msg, sizeof msg, "%s", req->err[0] ? req->err : "Failed to fetch");
        net_req_free(req);
        return JS_ThrowTypeError(ctx, "%s", msg);
    }
    return net_req_start(ctx, req);
}

GCValue js_fetch(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    CP_ACC("fetch()");
    const char *url = NULL;
    
    // Handle Request objects
    if (argc > 0) {
        GCValue url_val = argv[0];
        GCValue url_prop = JS_GetPropertyStr(ctx, url_val, "url");
        if (!JS_IsUndefined(url_prop)) {
            const char *url_from_req = JS_ToCString(ctx, url_prop);
            if (url_from_req && url_from_req[0]) {
                url = url_from_req;
            }
        }
        if (!url) {
            url = JS_ToCString(ctx, url_val);
        }
    }
    
    if (url) {
        record_captured_url(url);
    }
    
    // Get method from Request/init object
    const char *method = "GET";
    if (argc > 0 && JS_IsObject(argv[0])) {
        GCValue method_prop = JS_GetPropertyStr(ctx, argv[0], "method");
        if (!JS_IsUndefined(method_prop)) {
            const char *m = JS_ToCString(ctx, method_prop);
            if (m) method = m;
        }
    }
    if (argc > 1 && JS_IsObject(argv[1])) {
        GCValue method_prop = JS_GetPropertyStr(ctx, argv[1], "method");
        if (!JS_IsUndefined(method_prop)) {
            const char *m = JS_ToCString(ctx, method_prop);
            if (m) method = m;
        }
    }
    
    // CORS mode and credentials from init/Request
    char mode_buf[32] = "cors";
    char credentials_buf[32] = "same-origin";
    
    copy_opt(ctx, argc, argv, "mode", mode_buf, sizeof(mode_buf), "cors");
    copy_opt(ctx, argc, argv, "credentials", credentials_buf, sizeof(credentials_buf), "same-origin");

    // Extract POST body from fetch() arguments
    char *post_body = NULL;
    size_t post_body_len = 0;
    GCValue body_val = JS_UNDEFINED;        /* (its kind gives the default Content-Type) */

    // Priority 1: init.body
    if (!post_body && argc > 1 && JS_IsObject(argv[1])) {
        GCValue body_prop = JS_GetPropertyStr(ctx, argv[1], "body");
        post_body = extract_body(ctx, body_prop, &post_body_len);
        if (post_body) body_val = body_prop;
    }

    // Priority 2: Request.body
    if (!post_body && argc > 0 && JS_IsObject(argv[0])) {
        GCValue body_prop = JS_GetPropertyStr(ctx, argv[0], "body");
        post_body = extract_body(ctx, body_prop, &post_body_len);
        if (post_body) body_val = body_prop;
    }
    
    // Resolve blob: URLs locally
    if (url && strncmp(url, "blob:", 5) == 0) {
        if (post_body) free(post_body);
        GCValue blob_resp = resolve_blob_url_response(ctx, url);
        if (!JS_IsUndefined(blob_resp)) return blob_resp;
        // Fall through to default empty response
    }

    // data: URLs are decoded locally (Fetch spec "scheme fetch").
    if (url && url_is_data_url(url)) {
        if (post_body) free(post_body);
        size_t data_len = 0;
        uint8_t *data = data_url_decode(url, &data_len);
        if (!data) return reject_type_error(ctx, "Failed to fetch: malformed data: URL");
        GCValue response = create_response_from_data(ctx, url, (const char *)data, data_len, 200, "OK");
        free(data);
        GCValue global = JS_GetGlobalObject(ctx);
        GCValue promise_ctor = JS_GetPropertyStr(ctx, global, "Promise");
        GCValue resolve_fn = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
        GCValue args[1] = { response };
        return JS_Call(ctx, resolve_fn, promise_ctor, 1, args);
    }

    // Standard HTTP(S) handling with CORS enforcement.
    if (url && is_http_url(url)) {
        char origin[512];
        js_get_document_origin(ctx, origin, sizeof(origin));
        char request_origin[512];
        if (!parse_url_origin(url, request_origin, sizeof(request_origin))) {
            strncpy(request_origin, origin, sizeof(request_origin) - 1);
            request_origin[sizeof(request_origin) - 1] = '\0';
        }
        bool same_origin = is_same_origin(origin, request_origin);
        bool cors_no_cors = (strcasecmp(mode_buf, "no-cors") == 0);
        bool cors_same_origin_mode = (strcasecmp(mode_buf, "same-origin") == 0);
        bool credentials_include = (strcasecmp(credentials_buf, "include") == 0);
        bool send_credentials = same_origin || credentials_include;

        if (cors_same_origin_mode && !same_origin) {
            if (post_body) free(post_body);
            return reject_type_error(ctx, "Failed to fetch: same-origin mode requests must be same-origin");
        }

        char header_bufs[24][2048];
        const char *headers[24];
        int header_count = 0;

        if (argc > 1 && JS_IsObject(argv[1])) {
            GCValue headers_obj = JS_GetPropertyStr(ctx, argv[1], "headers");
            header_count = collect_user_headers(ctx, headers_obj, header_bufs, headers, 24);
        }

        bool has_content_type = false;
        bool has_origin = false;
        bool has_referer = false;
        bool has_cookie = false;
        for (int i = 0; i < header_count; i++) {
            if (strncasecmp(headers[i], "Content-Type:", 13) == 0) has_content_type = true;
            if (strncasecmp(headers[i], "Origin:", 7) == 0) has_origin = true;
            if (strncasecmp(headers[i], "Referer:", 8) == 0) has_referer = true;
            if (strncasecmp(headers[i], "Cookie:", 7) == 0) has_cookie = true;
        }
        char ct_type[256], ct_header[300];
        const char *ct = post_body && !has_content_type ? body_default_type(ctx, body_val, ct_type, sizeof(ct_type)) : NULL;
        if (ct && header_count < 24) {
            snprintf(ct_header, sizeof(ct_header), "Content-Type: %s", ct);
            headers[header_count++] = ct_header;
        }
        if (header_count < 24) headers[header_count++] = "Accept: */*";

        char origin_header[512];
        char referer_header[1024];
        char cookie_header[2048];
        /* (Fetch: an Origin header on a cors request across origins, or a method other than GET and HEAD) */
        if (!has_origin && ((!same_origin && !cors_no_cors) || (strcasecmp(method, "GET") && strcasecmp(method, "HEAD")))) {
            snprintf(origin_header, sizeof(origin_header), "Origin: %s", origin);
            if (header_count < 24) headers[header_count++] = origin_header;
        }
        if (!has_referer) {
            char doc_url[2048];
            doc_url[0] = '\0';
            GCValue global = JS_GetGlobalObject(ctx);
            GCValue location = JS_GetPropertyStr(ctx, global, "location");
            if (JS_IsObject(location)) {
                GCValue href = JS_GetPropertyStr(ctx, location, "href");
                const char *s = JS_IsString(href) ? JS_ToCString(ctx, href) : NULL;
                if (s) {
                    strncpy(doc_url, s, sizeof(doc_url) - 1);
                    doc_url[sizeof(doc_url) - 1] = '\0';
                    JS_FreeCString(ctx, s);
                }
            }
            dom_referrer_apply(ctx, doc_url, sizeof(doc_url));
            if (doc_url[0]) {
                snprintf(referer_header, sizeof(referer_header), "Referer: %s", doc_url);
                if (header_count < 24) headers[header_count++] = referer_header;
            }
        }
        if (send_credentials && !has_cookie) {
            const char *cookies = platform_http_get_cookies_for_request(url);
            if (cookies && cookies[0]) {
                snprintf(cookie_header, sizeof(cookie_header), "Cookie: %s", cookies);
                if (header_count < 24) headers[header_count++] = cookie_header;
                has_cookie = true;
            }
        }
        if (!send_credentials && !has_cookie) {
            /* Empty Cookie header tells the HTTP layer not to inject cookies. */
            if (header_count < 24) headers[header_count++] = "Cookie:";
            has_cookie = true;
        }

        // CORS preflight for cross-origin non-simple requests: sent by the
        // request's worker before the request itself.
        bool preflight = !same_origin && !cors_no_cors &&
                         cors_requires_preflight(method, headers, header_count);

        NetReq *req = net_req_new(url, method,
                                  post_body && post_body_len > 0 ? post_body : NULL, post_body_len,
                                  headers, header_count);
        if (post_body) free(post_body);
        post_body = NULL;
        if (!req) return reject_type_error(ctx, "Network request failed");
        req->cors_check = !same_origin && !cors_no_cors;
        req->preflight = preflight;
        req->credentials_include = credentials_include;
        snprintf(req->origin, sizeof(req->origin), "%s", origin);
        return net_req_start(ctx, req);
    }
    
    if (post_body) free(post_body);
    
    // Default mock response for data URLs and failed real requests
    GCValue response = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, response, "ok", JS_TRUE);
    JS_SetPropertyStr(ctx, response, "status", JS_NewInt32(ctx, 200));
    JS_SetPropertyStr(ctx, response, "statusText", JS_NewString(ctx, "OK"));
    JS_SetPropertyStr(ctx, response, "headers", JS_NewObject(ctx));
    JS_SetPropertyStr(ctx, response, "body", JS_NULL);
    JS_SetPropertyStr(ctx, response, "redirected", JS_FALSE);
    JS_SetPropertyStr(ctx, response, "type", JS_NewString(ctx, "basic"));
    JS_SetPropertyStr(ctx, response, "url", JS_NewString(ctx, url ? url : ""));
    
    JS_SetPropertyStr(ctx, response, "text", JS_NewCFunction(ctx, js_fetch_text, "text", 0));
    
    JS_SetPropertyStr(ctx, response, "json", JS_NewCFunction(ctx, js_fetch_json, "json", 0));
    
    JS_SetPropertyStr(ctx, response, "arrayBuffer", JS_NewCFunction(ctx, js_fetch_arrayBuffer, "arrayBuffer", 0));
    
    JS_SetPropertyStr(ctx, response, "blob", JS_NewCFunction(ctx, create_response_from_data_blob, "blob", 0));
    
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue promise_ctor = JS_GetPropertyStr(ctx, global, "Promise");
    GCValue resolve_fn = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
    GCValue args[1] = { response };
    return JS_Call(ctx, resolve_fn, promise_ctor, 1, args);
}


// External reference to DOM node class ID
extern JSClassID js_dom_node_class_id;

// Stub for CanvasRenderingContext2D.fillRect
static GCValue js_canvas_fill_rect(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    // No-op for color parsing
    (void)argc; (void)argv;
    return JS_UNDEFINED;
}

// Stub for CanvasRenderingContext2D.clearRect
static GCValue js_canvas_clear_rect(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    // No-op for color parsing
    (void)argc; (void)argv;
    return JS_UNDEFINED;
}

// CanvasRenderingContext2D.getImageData stub
static GCValue js_canvas_get_image_data(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    // Return mock ImageData with transparent black pixel
    GCValue image_data = JS_NewObject(ctx);
    if (!JS_IsException(image_data)) {
        // Create data array [0, 0, 0, 0] (transparent black)
        GCValue data = JS_NewArray(ctx);
        if (!JS_IsException(data)) {
            JS_SetPropertyUint32(ctx, data, 0, JS_NewInt32(ctx, 0));
            JS_SetPropertyUint32(ctx, data, 1, JS_NewInt32(ctx, 0));
            JS_SetPropertyUint32(ctx, data, 2, JS_NewInt32(ctx, 0));
            JS_SetPropertyUint32(ctx, data, 3, JS_NewInt32(ctx, 0));
            JS_SetPropertyStr(ctx, image_data, "data", data);
        }
        JS_SetPropertyStr(ctx, image_data, "width", JS_NewInt32(ctx, 1));
        JS_SetPropertyStr(ctx, image_data, "height", JS_NewInt32(ctx, 1));
    }
    return image_data;
}

// Canvas getContext method
static GCValue js_canvas_get_context(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (argc < 1) {
        return JS_NULL;
    }
    
    const char *context_type = JS_ToCString(ctx, argv[0]);
    if (!context_type) {
        return JS_NULL;
    }
    
    // Only support "2d" context for color parsing
    if (strcasecmp(context_type, "2d") != 0) {
        return JS_NULL;
    }
    
    // Create a minimal 2D rendering context for color parsing
    GCValue ctx2d = JS_NewObject(ctx);
    if (JS_IsException(ctx2d)) {
        return JS_NULL;
    }
    
    // Add fillStyle property (just a string property, getter/setter would be better but this works for basic parsing)
    JS_SetPropertyStr(ctx, ctx2d, "fillStyle", JS_NewString(ctx, "#000"));
    
    // Add methods needed by the Web Animations polyfill
    JS_SetPropertyStr(ctx, ctx2d, "fillRect",
        JS_NewCFunction(ctx, js_canvas_fill_rect, "fillRect", 4));
    JS_SetPropertyStr(ctx, ctx2d, "clearRect",
        JS_NewCFunction(ctx, js_canvas_clear_rect, "clearRect", 4));
    JS_SetPropertyStr(ctx, ctx2d, "getImageData",
        JS_NewCFunction(ctx, js_canvas_get_image_data, "getImageData", 4));
    
    return ctx2d;
}

JSCFunction *js_canvas_get_context_fn(void) { return js_canvas_get_context; }

/* A new element style object (CSSStyleDeclaration).  Its prototype carries
 * the cssText / length accessors; without it `style.cssText = ...` would
 * only store a plain property and declare nothing. */
GCValue css_new_style_object(JSContextHandle ctx, GCValue el) {
    NodeId n = dom_node_of(el);
    GCValue style = css_style_decl_new(ctx, n, n ? dom_get_attr_str(n, "style") : NULL);
    return JS_IsException(style) ? JS_UNDEFINED : style;
}

// Document and Element stubs with createElement support
/* Names (DOM 1.4 "valid element local name", "valid namespace prefix"). */
static bool ascii_ws_or_bad(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r' || c == 0 || c == '/' || c == '>';
}

static bool valid_element_local_name(const char *s, size_t n) {
    if (!n) return false;
    unsigned char c = (unsigned char)s[0];
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
        for (size_t i = 0; i < n; i++)
            if (ascii_ws_or_bad((unsigned char)s[i])) return false;
        return true;
    }
    if (c != ':' && c != '_' && c < 0x80) return false;
    for (size_t i = 1; i < n; i++) {
        c = (unsigned char)s[i];
        if (!(c >= 0x80 || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '-' || c == '.' || c == ':' || c == '_'))
            return false;
    }
    return true;
}

static bool valid_namespace_prefix(const char *s, size_t n) {
    if (!n) return false;
    for (size_t i = 0; i < n; i++)
        if (ascii_ws_or_bad((unsigned char)s[i])) return false;
    return true;
}

/* The document a create method is called on (the page's if it is not one). */
static NodeId this_document(GCValue this_val) {
    NodeId d = dom_node_of(this_val);
    return dom_kind(d) == DOM_K_DOCUMENT ? d : g_dom_document;
}

/* A new element of document this_val (DOM "create an element"): its
 * template contents, ownerDocument, and a defined custom element's upgrade. */
static GCValue create_element_named(JSContextHandle ctx, GCValue this_val, uint32_t ns, const char *prefix, size_t pn,
                                    const char *local, size_t ln) {
    NodeId owner = this_document(this_val);
    NodeId el = dom_create_element_str(local, ln, owner);
    bool exact = ns == DOM_NS_HTML && !prefix;
    for (size_t i = 0; exact && i < ln; i++) exact = !(local[i] >= 'A' && local[i] <= 'Z');
    if (!exact) dom_set_element_name(el, ns, prefix, pn, local, ln);
    bool tmpl = ns == DOM_NS_HTML && ln == 8 && !memcmp(local, "template", 8);
    if (tmpl) dom_set_template_content(el, dom_create_fragment(template_contents_owner(owner)));
    GCValue elem = dom_js(ctx, el);
    if (!JS_IsObject(elem)) return JS_NULL;
    if (tmpl) {
        GCValue content = dom_js(ctx, dom_template_content(el));
        if (JS_IsObject(content)) dom_node_set_owner_document(ctx, content, this_val);
    }
    dom_node_set_owner_document(ctx, elem, this_val);
    // Synchronously upgrade script-created custom elements when a definition
    // is already registered.  Push a CEReactions stack frame so that nested
    // constructors/insertions (e.g. Polymer stamping shadow DOM) queue their
    // lifecycle callbacks instead of running them immediately; flush the
    // reactions before popping the frame so connectedCallbacks run in the
    // correct order.  A depth guard prevents runaway recursion when
    // constructors stamp deep templates.
    js_cyber_ce_push_stack(ctx);
    if (ns == DOM_NS_HTML && memchr(local, '-', ln)) {
        GCValue global_obj = JS_GetGlobalObject(ctx);
        GCValue customElements = JS_GetPropertyStr(ctx, global_obj, "customElements");
        if (JS_IsObject(customElements)) {
            GCValue get_fn = JS_GetPropertyStr(ctx, customElements, "get");
            if (JS_IsFunction(ctx, get_fn)) {
                GCValue tag_val = JS_NewStringLen(ctx, local, ln);
                GCValue ctor = JS_Call(ctx, get_fn, customElements, 1, &tag_val);
                if (!JS_IsException(ctor) && !JS_IsNull(ctor) && !JS_IsUndefined(ctor) && JS_IsFunction(ctx, ctor)) {
                    GCValue upgraded = JS_GetPropertyStr(ctx, elem, "__CE_upgraded");
                    if (!JS_ToBool(ctx, upgraded)) {
                        if (js_cyber_ce_upgrade_depth() < 8) {
                            js_cyber_upgrade_element(ctx, JS_UNDEFINED, 1, &elem);
                            /* (HTML "create an element", synchronous: the constructed element may not have attributes,
                             * children or a parent; with any, or a failed constructor, an HTMLUnknownElement, the
                             * NotSupportedError reported) */
                            bool failed_ = JS_ToBool(ctx, JS_GetPropertyStr(ctx, elem, "__CE_failed")) > 0;
                            const char *why_ = NULL;
                            if (!failed_) {
                                if (dom_attr_count(el) > 0) why_ = "The result must not have attributes";
                                else if (dom_first_child(el) != DOM_NULL) why_ = "The result must not have children";
                                else if (dom_parent(el) != DOM_NULL) why_ = "The result must not have a parent";
                            }
                            if (failed_ || why_) {
                                if (why_) {
                                    GCValue exc_ = throw_dom_exception(ctx, "NotSupportedError", why_);
                                    (void)exc_;
                                    GCValue e_ = JS_GetException(ctx);
                                    GCValue rep_ = JS_GetPropertyStr(ctx, global_obj, "reportError");
                                    if (JS_IsFunction(ctx, rep_)) { GCValue rr_ = JS_Call(ctx, rep_, global_obj, 1, &e_); if (JS_IsException(rr_)) JS_GetException(ctx); }
                                }
                                /* (a new element, HTMLUnknownElement, of that name) */
                                NodeId un_ = dom_create_element_str(local, ln, owner);
                                if (!exact) dom_set_element_name(un_, ns, prefix, pn, local, ln);
                                GCValue ue_ = dom_js(ctx, un_);
                                if (JS_IsObject(ue_)) {
                                    dom_node_set_owner_document(ctx, ue_, this_val);
                                    JS_SetPropertyStr(ctx, ue_, "__CE_upgraded", JS_TRUE);
                                    JS_SetPropertyStr(ctx, ue_, "__CE_failed", JS_TRUE);
                                    GCValue uc_ = JS_GetPropertyStr(ctx, global_obj, "HTMLUnknownElement");
                                    GCValue up_ = JS_IsObject(uc_) ? JS_GetPropertyStr(ctx, uc_, "prototype") : JS_UNDEFINED;
                                    if (JS_IsObject(up_)) JS_SetPrototype(ctx, ue_, up_);
                                    elem = ue_;
                                }
                            }
                        } else {
                            js_cyber_ce_enqueue_upgrade(ctx, JS_UNDEFINED, 1, &elem);
                            js_cyber_ce_schedule_flush(ctx);
                        }
                    }
                }
                if (JS_IsException(ctor)) JS_GetException(ctx);
            }
        }
    }
    js_cyber_ce_flush_reactions(ctx, JS_UNDEFINED, 0, NULL);
    js_cyber_ce_pop_stack(ctx);
    return elem;
}

/* document.createElementNS(namespace, qualifiedName) (DOM "validate and
 * extract"). */
/* (an options object naming a customElementRegistry where this realm has no scoped registries set up yet:
 * platform_api.js's set up (__cyberScopedInstall), the call made again through what it wraps) */
bool cyber_scoped_ce_redirect(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv, int idx, const char *method, GCValue *out) {
    if (argc <= idx || !JS_IsObject(argv[idx])) return false;
    GCValue g = JS_GetGlobalObject(ctx);
    GCValue done = JS_GetPropertyStr(ctx, g, "__cyberScopedCE");
    if (!JS_IsUndefined(done)) return false;
    GCValue key = JS_GetPropertyStr(ctx, argv[idx], "customElementRegistry");
    if (JS_IsException(key)) { *out = key; return true; }
    if (JS_IsUndefined(key)) return false;
    GCValue inst = JS_GetPropertyStr(ctx, g, "__cyberScopedInstall");
    if (!JS_IsFunction(ctx, inst)) return false;
    GCValue r = JS_Call(ctx, inst, g, 0, NULL);
    if (JS_IsException(r)) { *out = r; return true; }
    GCValue f = JS_GetPropertyStr(ctx, this_val, method);
    if (!JS_IsFunction(ctx, f)) return false;
    *out = JS_Call(ctx, f, this_val, argc, argv);
    return true;
}

GCValue js_document_create_element_ns(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (argc < 2) return JS_ThrowTypeError(ctx, "Failed to execute 'createElementNS' on 'Document': 2 arguments required.");
    GCValue redo_;
    if (cyber_scoped_ce_redirect(ctx, this_val, argc, argv, 2, "createElementNS", &redo_)) return redo_;
    size_t un = 0, qn = 0;
    const char *uri = NULL;
    if (!JS_IsNull(argv[0]) && !JS_IsUndefined(argv[0])) {
        uri = JS_ToCStringLen(ctx, &un, argv[0]);
        if (!uri) return JS_EXCEPTION;
    }
    const char *q = JS_ToCStringLen(ctx, &qn, argv[1]);
    if (!q) return JS_EXCEPTION;
    uint32_t ns = dom_ns_of(uri, un);
    const char *colon = memchr(q, ':', qn), *local = q, *prefix = NULL;
    size_t ln = qn, pn = 0;
    if (colon) {
        prefix = q;
        pn = (size_t)(colon - q);
        local = colon + 1;
        ln = qn - pn - 1;
        if (!valid_namespace_prefix(prefix, pn))
            return throw_dom_exception(ctx, "InvalidCharacterError", "The namespace prefix is not valid.");
    }
    if (!valid_element_local_name(local, ln))
        return throw_dom_exception(ctx, "InvalidCharacterError", "The local name is not valid.");
    bool xmlns_name = (qn == 5 && !memcmp(q, "xmlns", 5)) || (pn == 5 && !memcmp(prefix, "xmlns", 5));
    if ((prefix && ns == DOM_NS_NULL) || (pn == 3 && !memcmp(prefix, "xml", 3) && ns != DOM_NS_XML) ||
        (xmlns_name && ns != DOM_NS_XMLNS) || (ns == DOM_NS_XMLNS && !xmlns_name))
        return throw_dom_exception(ctx, "NamespaceError", "The namespace and qualified name do not go together.");
    return create_element_named(ctx, this_val, ns, prefix, pn, local, ln);
}

/* document.createElement(localName, options): an HTML element (lower-cased in
 * an HTML document), or in an XML document one in no namespace (unless the
 * document is XHTML).  options ({is}) is ignored. */
GCValue js_document_create_element(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (argc < 1) return JS_ThrowTypeError(ctx, "Failed to execute 'createElement' on 'Document': 1 argument required.");
    GCValue redo_;
    if (cyber_scoped_ce_redirect(ctx, this_val, argc, argv, 1, "createElement", &redo_)) return redo_;
    size_t n = 0;
    const char *name = JS_ToCStringLen(ctx, &n, argv[0]);
    if (!name) return JS_EXCEPTION;
    if (!valid_element_local_name(name, n))
        return throw_dom_exception(ctx, "InvalidCharacterError", "The tag name provided is not a valid name.");
    NodeId doc = this_document(this_val);
    uint32_t ns = DOM_NS_HTML;
    if (!dom_is_html_document(doc)) {
        GCValue ct = JS_GetPropertyStr(ctx, this_val, "contentType");
        const char *t = JS_IsString(ct) ? JS_ToCString(ctx, ct) : NULL;
        if (!t || strcmp(t, "application/xhtml+xml")) ns = DOM_NS_NULL;
    }
    char small[256], *low = NULL;
    if (dom_is_html_document(doc)) {
        low = n < sizeof small ? small : malloc(n + 1);
        for (size_t i = 0; i < n; i++) low[i] = (char)(name[i] >= 'A' && name[i] <= 'Z' ? name[i] + 32 : name[i]);
        name = low;
    }
    GCValue r = create_element_named(ctx, this_val, ns, NULL, 0, name, n);
    if (low && low != small) free(low);
    /* (options.is, an HTML element: its is value, and the definition's upgrade when there is one) */
    if (argc > 1 && JS_IsObject(argv[1]) && ns == DOM_NS_HTML && JS_IsObject(r)) {
        GCValue isv = JS_GetPropertyStr(ctx, argv[1], "is");
        if (JS_IsException(isv)) return JS_EXCEPTION;
        if (!JS_IsUndefined(isv)) {
            size_t il = 0;
            const char *is = JS_ToCStringLen(ctx, &il, isv);
            if (!is) return JS_EXCEPTION;
            NodeId en = dom_node_of(r);
            if (en && il && !memchr(dom_local_name(en) ? dom_local_name(en) : "", '-', strlen(dom_local_name(en) ? dom_local_name(en) : ""))) {
                dom_set_ce_is(en, is, il);
                js_cyber_ce_push_stack(ctx);
                js_cyber_upgrade_element(ctx, JS_UNDEFINED, 1, &r);
                js_cyber_ce_flush_reactions(ctx, JS_UNDEFINED, 0, NULL);
                js_cyber_ce_pop_stack(ctx);
            }
            JS_FreeCString(ctx, is);
        }
    }
    return r;
}

static GCValue js_document_get_element_by_id(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (argc < 1) return JS_NULL;
    const char *id = JS_ToCString(ctx, argv[0]);
    if (!id || !*id) return JS_NULL;

    GCValue doc_elem = JS_GetPropertyStr(ctx, this_val, "documentElement");
    if (JS_IsUndefined(doc_elem) || JS_IsNull(doc_elem)) return JS_NULL;

    // Build a simple #id selector.
    char selector[256];
    snprintf(selector, sizeof(selector), "#%s", id);
    GCValue args[1] = { JS_NewString(ctx, selector) };
    return js_element_querySelector_real(ctx, doc_elem, 1, args);
}

static GCValue js_document_query_selector(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    GCValue doc_elem = JS_GetPropertyStr(ctx, this_val, "documentElement");
    if (JS_IsUndefined(doc_elem) || JS_IsNull(doc_elem)) return JS_NULL;
    return js_element_querySelector_real(ctx, doc_elem, argc, argv);
}

static GCValue js_document_query_selector_all(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    GCValue doc_elem = JS_GetPropertyStr(ctx, this_val, "documentElement");
    if (JS_IsUndefined(doc_elem) || JS_IsNull(doc_elem)) return JS_NewArray(ctx);
    return js_element_querySelectorAll_real(ctx, doc_elem, argc, argv);
}

static GCValue js_document_get_head(JSContextHandle ctx, GCValue this_val) {
    GCValue head = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, head, "appendChild", JS_NewCFunction(ctx, js_dummy_function, "appendChild", 1));
    return head;
}

static GCValue js_document_get_body(JSContextHandle ctx, GCValue this_val) {
    GCValue body = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, body, "appendChild", JS_NewCFunction(ctx, js_dummy_function, "appendChild", 1));
    return body;
}

static GCValue js_document_get_document_element(JSContextHandle ctx, GCValue this_val) {
    GCValue html = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, html, "getAttribute", JS_NewCFunction(ctx, js_dummy_function, "getAttribute", 1));
    return html;
}

static GCValue js_element_add_event_listener(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    // Store event handlers on the element for dispatch
    const char *event = JS_ToCString(ctx, argv[0]);
    if (event) {
        char prop[128];
        snprintf(prop, sizeof(prop), "__on%s", event);
        JS_SetPropertyStr(ctx, this_val, prop, argv[1]);
    }
    return JS_UNDEFINED;
}

static GCValue js_element_remove_event_listener(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    return JS_UNDEFINED;
}

// Native logging function for JavaScript debugging
// Logs to Android logcat so we can see JS-side decryption results
static GCValue js_bgmdwnldr_log(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)ctx;
    (void)this_val;
    
    for (int i = 0; i < argc; i++) {
        const char *str = JS_ToCString(ctx, argv[i]);
        if (str) {
            platform_log(LOG_LEVEL_INFO, "js_quickjs", "[JS] %s", str);
        }
    }
    return JS_UNDEFINED;
}

// Called from quickjs.c when a global var is defined
// This immediately syncs the var to window object
// Note: This function is called directly from quickjs.c via forward declaration
void js_quickjs_on_global_var_defined(JSContextHandle ctx, JSAtom var_name)
{
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue window_obj = JS_GetPropertyStr(ctx, global, "window");
    
    // Skip if window doesn't exist or isn't an object
    if (JS_IsUndefined(window_obj) || JS_IsNull(window_obj) || !JS_IsObject(window_obj)) {
        
        
        return;
    }
    
    // Skip if window === global (no need to sync to itself)
    // We check this by comparing using JS_StrictEq which returns 1 if equal
    int is_equal = JS_StrictEq(ctx, window_obj, global);
    if (is_equal == 1) {
        return;
    }
    
    // Skip internal properties
    const char *prop_name = JS_AtomToCString(ctx, var_name);
    if (!prop_name) {
        return;
    }
    
    // Skip properties that shouldn't be synced
    if (prop_name[0] == '_' || 
        strcmp(prop_name, "window") == 0 ||
        strcmp(prop_name, "globalThis") == 0 ||
        strcmp(prop_name, "self") == 0 ||
        strcmp(prop_name, "top") == 0 ||
        strcmp(prop_name, "parent") == 0 ||
        strcmp(prop_name, "location") == 0 ||
        strcmp(prop_name, "document") == 0 ||
        strcmp(prop_name, "console") == 0) {
        return;
    }
    
    // Check if property already exists on window
    int has_prop = JS_HasProperty(ctx, window_obj, var_name);
    
    // If not on window, copy it from global
    if (!has_prop) {
        GCValue val = JS_GetProperty(ctx, global, var_name);
        if (!JS_IsException(val)) {
            // Skip undefined values - the callback may be called during closure
            // creation before the variable is actually initialized
            if (!JS_IsUndefined(val)) {
                // With GCValue, just set the property directly
                JS_SetProperty(ctx, window_obj, var_name, val);
            }
        }
    }
    
}

// Initialize browser environment
static void init_browser_environment(JSContextHandle ctx) {
    log_to_file("js_quickjs", "init_browser_environment starting...");
    
    log_to_file("js_quickjs", "Getting global object...");
    GCValue global = JS_GetGlobalObject(ctx);
    
    // Register native logging function
    log_to_file("js_quickjs", "Registering __bgmdwnldr_log...");
    GCValue log_func = JS_NewCFunction(ctx, js_bgmdwnldr_log, "__bgmdwnldr_log", 1);
    log_to_file("js_quickjs", "Created C function, setting property...");
    JS_SetPropertyStr(ctx, global, "__bgmdwnldr_log", log_func);
    log_to_file("js_quickjs", "Property set");
    
    // Initialize all browser stubs (DOM, window, document, XMLHttpRequest, etc.)
    // This sets up constructors, prototype chains, and document.body
    log_to_file("js_quickjs", "Calling init_browser_api_impl...");
    init_browser_api_impl(ctx, global);
    log_to_file("js_quickjs", "init_browser_api_impl complete");
    
    log_to_file("js_quickjs", "init_browser_environment complete");
    
    // Note: This QuickJS uses garbage collection, no need to free values explicitly
    (void)global;  // Suppress unused warning
}

// Static initializer for class IDs (constructor attribute, GCC and Clang).
// NOTE: This is now also called manually during GC reset
static void js_quickjs_do_init_class_ids(void) {
    if (js_xhr_class_id == 0) {
        JS_NewClassID(&js_xhr_class_id);
    }
    if (js_video_class_id == 0) {
        JS_NewClassID(&js_video_class_id);
    }
}

void __attribute__((constructor)) js_quickjs_init_class_ids_ctor(void) {
    js_quickjs_do_init_class_ids();
}

void js_quickjs_init_class_ids(void) {
    js_quickjs_do_init_class_ids();
}

/* Reset class IDs - called during GC full reset */
void js_quickjs_reset_class_ids(void) {
    js_xhr_class_id = 0;
    js_video_class_id = 0;
    /* Reinitialize immediately */
    js_quickjs_init_class_ids();
}

/* Register XMLHttpRequest and HTMLVideoElement with a runtime (once).  Every
 * runtime that creates these objects needs it: without the class's gc_mark,
 * a concurrent major cycle never marks what their data holds (a <video>'s
 * DomWrap record with its style and tree objects, an XHR's callbacks), and
 * frees it while the object is alive. */
void js_quickjs_register_classes(JSRuntimeHandle rt) {
    static const JSClassDef xhr_def = {.class_name = "XMLHttpRequest", .finalizer = js_xhr_finalizer, .gc_mark = js_xhr_mark};
    static const JSClassDef video_def = {.class_name = "HTMLVideoElement", .finalizer = js_video_finalizer, .gc_mark = js_video_mark};
    js_quickjs_init_class_ids();
    if (!JS_IsRegisteredClass(rt, js_xhr_class_id) && JS_NewClass(rt, js_xhr_class_id, &xhr_def) < 0)
        platform_log(LOG_LEVEL_WARN, "js_quickjs", "Failed to register XMLHttpRequest class");
    if (!JS_IsRegisteredClass(rt, js_video_class_id) && JS_NewClass(rt, js_video_class_id, &video_def) < 0)
        platform_log(LOG_LEVEL_WARN, "js_quickjs", "Failed to register HTMLVideoElement class");
}

bool js_quickjs_init(void) {
    // Initialize unified GC first - all memory comes from here
    if (!gc_is_initialized()) {
        if (!gc_init()) {
            return false;
        }
    }
    return true;
}

bool js_quickjs_create_runtime(void) {
    if (!gc_is_initialized()) {
        platform_log(LOG_LEVEL_ERROR, "js_quickjs", 
            "GC not initialized, call js_quickjs_init first");
        return false;
    }
    
    // Create runtime using unified GC allocator
    platform_log(LOG_LEVEL_INFO, "js_quickjs", "Creating global runtime...");
    g_js_runtime = JS_NewRuntime();
    if (!SAFE_VALID(g_js_runtime)) {
        platform_log(LOG_LEVEL_ERROR, "js_quickjs", "Runtime creation failed");
        return false;
    }
    platform_log(LOG_LEVEL_INFO, "js_quickjs", "Global runtime created: %u", SAFE_HANDLE(g_js_runtime));
    
    // Allocate per-document CSS index tables (id/class/tag).
    css_document_state_ensure(g_js_runtime);
    
    // Set limits after successful runtime creation
    JS_SetMemoryLimit(g_js_runtime, 1024 * 1024 * 1024); // 1GB
    JS_SetMaxStackSize(g_js_runtime, js_stack_budget());
    
    // Create context - this initializes built-in objects
    platform_log(LOG_LEVEL_INFO, "js_quickjs", "Creating global context...");
    g_js_context = JS_NewContext(g_js_runtime);
    if (g_js_context != GC_HANDLE_NULL)
        JS_EnableScriptPrecompile(g_js_context);
    
    if (!SAFE_VALID(g_js_context)) {
        platform_log(LOG_LEVEL_ERROR, "js_quickjs", "Context creation failed");
        return false;
    }
    platform_log(LOG_LEVEL_INFO, "js_quickjs", "Global context created: %u", SAFE_HANDLE(g_js_context));
    
    // Enable eval() support - required by many player scripts
    platform_log(LOG_LEVEL_INFO, "js_quickjs", "Enabling eval() support...");
    JS_AddIntrinsicEval(g_js_context);
    
    // Enable RegExp support - required by most page scripts
    platform_log(LOG_LEVEL_INFO, "js_quickjs", "Enabling RegExp support...");
    JS_AddIntrinsicRegExp(g_js_context);
    
    // Enable Promise support - required by modern page scripts
    platform_log(LOG_LEVEL_INFO, "js_quickjs", "Enabling Promise support...");
    JS_AddIntrinsicPromise(g_js_context);
    
    // Enable Map, Set, WeakMap, WeakSet - REQUIRED for Polymer and modern frameworks
    platform_log(LOG_LEVEL_INFO, "js_quickjs", "Enabling Map/Set/WeakMap support...");
    JS_AddIntrinsicMapSet(g_js_context);
    
    // Enable TypedArrays (Uint8Array, etc.) - REQUIRED for some player scripts
    platform_log(LOG_LEVEL_INFO, "js_quickjs", "Enabling TypedArray support...");
    JS_AddIntrinsicTypedArrays(g_js_context);
    
    // Enable JSON support
    platform_log(LOG_LEVEL_INFO, "js_quickjs", "Enabling JSON support...");
    JS_AddIntrinsicJSON(g_js_context);

    // Enable Proxy support - required by modern frameworks and by spec-correct
    // lazy dependency-injection fallbacks without source-code patches.
    platform_log(LOG_LEVEL_INFO, "js_quickjs", "Enabling Proxy support...");
    JS_AddIntrinsicProxy(g_js_context);
    
    js_quickjs_register_classes(g_js_runtime);

    // Initialize full browser environment with all necessary APIs
    platform_log(LOG_LEVEL_INFO, "js_quickjs", "Initializing browser environment...");
    init_browser_environment(g_js_context);
    platform_log(LOG_LEVEL_INFO, "js_quickjs", "Browser environment initialized");
    
    return true;
}

/* Set up initial DOM state - called once during app initialization.
 * Ensures document.body exists so that scripts can append elements.
 * The actual DOM content should be populated from parsed HTML via
 * html_populate_js_document() when HTML is available.
 */
void js_quickjs_setup_initial_dom(void) {
    if (!SAFE_VALID(g_js_context)) {
        log_to_file("js_quickjs", "Cannot setup DOM: context not initialized");
        return;
    }
    
    JSContextHandle ctx = g_js_context;
    
    /* Minimal setup: ensure document.body exists */
    const char *ensure_body_js = 
        "if (typeof document !== 'undefined') {\n"
        "  try {\n"
        "    if (!document.body) {\n"
        "      (function () { var b = document.createElement('body');\n"   /* (in a function: no global 'body' over a named element) */
        "      document.body = b;\n"
        "      if (document.documentElement) {\n"
        "        document.documentElement.appendChild(b);\n"
        "      } })();\n"
        "    }\n"
        "  } catch(e) {\n"
        "    console.log('Error ensuring body: ' + e.message);\n"
        "  }\n"
        "}\n"
    ;
    
    GCValue result = JS_Eval(ctx, ensure_body_js, strlen(ensure_body_js), "<ensure_body>", 0);
    if (JS_IsException(result)) {
        js_quickjs_log_exception(ctx, "js_quickjs", 
            "Ensure body script threw exception: %s", false);
    }
    
    log_to_file("js_quickjs", "Initial DOM setup complete");
}

void js_quickjs_clear_captured_urls(void) {
    pthread_mutex_lock(&g_url_mutex);
    g_captured_url_count = 0;
    memset(g_captured_urls, 0, sizeof(g_captured_urls));
    pthread_mutex_unlock(&g_url_mutex);
}

/* (rounds of due timers a pump runs: a parser script's pump only one, html_media_extract.c run_script, so timers the
 * script's own timers queue wait for the parser, as an event loop's tasks would) */
int g_script_pump_rounds = 100;
void js_quickjs_pump_timers_and_jobs(void) {
    if (!SAFE_VALID(g_js_context)) return;
    JSRuntimeHandle rt = JS_GetRuntime(g_js_context);
    int iterations = 0;
    int callbacks_remaining = 1000;  /* Guard against runaway interval loops */
    int rounds = g_script_pump_rounds;
    /* (in real time, at most ~50 ms of them: a page whose animation frames
     * each lay it out (seconds of them, between two of its scripts) leaves
     * the rest to the event loop, which runs them after; the page's virtual
     * or deterministic clock runs them all, as before) */
    extern bool page_clock_virtual(void);
    extern bool det_clock_on(void);
    unsigned long long budget_end = page_clock_virtual() || det_clock_on() ? 0 : platform_get_time_ms() + 50;
    while (iterations < rounds && callbacks_remaining > 0) {
        if (budget_end && iterations > 0 && platform_get_time_ms() >= budget_end) break;
        int processed = timer_process_due(g_js_context);
        if (processed > callbacks_remaining) processed = callbacks_remaining;
        callbacks_remaining -= processed;
        int jobs = 0;
        JSContextHandle pctx = GC_HANDLE_NULL;
        int ret;
        for (;;) {
            if (callbacks_remaining <= 0) break;
            CP_ACC("promise job (pump)");
            if ((ret = JS_ExecutePendingJob(rt, &pctx)) <= 0) break;
            jobs++;
            callbacks_remaining--;
        }
        (void)ret;
        if (processed == 0 && jobs == 0) break;
        iterations++;
    }
}

void js_quickjs_dispatch_lifecycle_events(void) {
    if (!SAFE_VALID(g_js_context)) return;
    const char *lifecycle_js =
        "(window.__cyberDocSet ? __cyberDocSet(document, 'readyState', 'interactive') : (document.readyState = 'interactive'));"
        "var dcl = new Event('DOMContentLoaded', { bubbles: true });"
        "document.dispatchEvent(dcl);"
        "(window.__cyberDocSet ? __cyberDocSet(document, 'readyState', 'complete') : (document.readyState = 'complete'));"
        "var loadEvt = new Event('load');"
        "window.dispatchEvent(loadEvt);"
        "document.dispatchEvent(loadEvt);";
    GCValue result = JS_Eval(g_js_context, lifecycle_js, strlen(lifecycle_js),
                             "<lifecycle>", JS_EVAL_TYPE_GLOBAL);
    (void)result;
}

void js_quickjs_cleanup(void) {
    pthread_mutex_lock(&g_url_mutex);
    g_captured_url_count = 0;
    /* Clear all captured URLs */
    memset(g_captured_urls, 0, sizeof(g_captured_urls));
    pthread_mutex_unlock(&g_url_mutex);
    
    /* 
     * With unified GC, all memory (including runtime, context, and all JS objects)
     * is allocated from the GC heap. We don't call JS_FreeRuntime/JS_FreeContext
     * because they would try to traverse and free objects individually, which
     * conflicts with the unified GC's memory layout.
     * 
     * Instead, we just reset the global pointers and let gc_cleanup() free
     * the entire heap in one operation.
     */
    // Free CSS index tables before the runtime pointer is reset.
    css_document_state_destroy(g_js_runtime);

    g_js_context = GC_HANDLE_NULL;
    g_js_runtime = GC_HANDLE_NULL;
    
    // Cleanup unified GC - this frees the entire heap including all JS objects
    gc_cleanup();
}

/* Execute scripts in the global QuickJS context and extract a string value.
 * This is used for true browser emulation: we load the watch page scripts,
 * let them populate window.ytcfg, then read values like visitorData from
 * the live JavaScript objects — just like a real browser does.
 */
bool js_quickjs_extract_value(const char **scripts, const size_t *script_lens,
                              int script_count, const char *js_expr,
                              char *out_value, size_t out_value_len) {
    if (!SAFE_VALID(g_js_context) || !scripts || script_count <= 0 ||
        !js_expr || !out_value || out_value_len == 0) {
        log_to_file("js_quickjs", "extract_value: invalid arguments");
        return false;
    }
    
    JSContextHandle ctx = g_js_context;
    int success_count = 0;
    
    // Execute each script, catching exceptions so one bad script doesn't
    // stop the whole initialization chain (mirrors real browser behavior)
    for (int i = 0; i < script_count; i++) {
        if (!scripts[i] || script_lens[i] == 0) continue;
        
        char filename[64];
        snprintf(filename, sizeof(filename), "<visitor_extract_%d>", i);
        
        GCValue result = JS_Eval(ctx, scripts[i], script_lens[i], filename, JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(result)) {
            js_quickjs_log_exception(ctx, "js_quickjs",
                "extract_value: script %d threw exception (non-fatal): %s", false);
        } else {
            success_count++;
        }
    }
    
    log_to_file("js_quickjs", "extract_value: executed %d/%d scripts successfully",
                success_count, script_count);
    
    // Evaluate the expression to extract the desired value
    GCValue expr_result = JS_Eval(ctx, js_expr, strlen(js_expr), "<extract_expr>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(expr_result)) {
        js_quickjs_log_exception(ctx, "js_quickjs",
            "extract_value: expression threw exception: %s", false);
        return false;
    }
    
    // Check for null/undefined
    if (JS_IsNull(expr_result) || JS_IsUndefined(expr_result)) {
        log_to_file("js_quickjs", "extract_value: expression returned null/undefined");
        return false;
    }
    
    // Convert to string
    const char *str = JS_ToCString(ctx, expr_result);
    if (!str || str[0] == '\0') {
        log_to_file("js_quickjs", "extract_value: expression returned empty string");
        return false;
    }
    
    size_t len = strlen(str);
    if (len >= out_value_len) len = out_value_len - 1;
    memcpy(out_value, str, len);
    out_value[len] = '\0';
    
    log_to_file("js_quickjs", "extract_value: extracted value (len=%zu)", len);
    return true;
}

// Helper to extract attribute value from HTML tag
static char* extract_attr(const char *html, const char *tag_end, const char *attr_name) {
    const char *attr = strstr(html, attr_name);
    if (!attr || attr > tag_end) return NULL;
    
    attr += strlen(attr_name);
    while (*attr && isspace((unsigned char)*attr)) attr++;
    if (*attr != '=') return NULL;
    attr++;
    while (*attr && isspace((unsigned char)*attr)) attr++;
    
    char quote = *attr;
    if (quote != '"' && quote != '\'') return NULL;
    
    attr++;
    const char *end = strchr(attr, quote);
    if (!end || end > tag_end) return NULL;
    
    size_t len = end - attr;
    char *value = (char *)malloc(len + 1);
    if (value) {
        strncpy(value, attr, len);
        value[len] = '\0';
    }
    return value;
}

/* Cooperative execution timeout. The QuickJS interpreter checks the handler
 * between bytecode instructions, so pure-JS infinite loops are caught safely.
 * Hangs inside C functions still require those functions to be fixed. */
struct js_exec_timeout_state {
    struct timespec start;
    double limit_seconds;
};

static int js_exec_timeout_handler(JSRuntimeHandle rt, void *opaque) {
    (void)rt;
    struct js_exec_timeout_state *state = (struct js_exec_timeout_state *)opaque;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    double elapsed = (now.tv_sec - state->start.tv_sec) +
                     (now.tv_nsec - state->start.tv_nsec) / 1e9;
    return elapsed > state->limit_seconds ? 1 : 0;
}

/* A module of the page: compiled, import.meta.url set to its URL, then
 * linked and evaluated (its imports load through the module loader).
 * Returns its evaluation promise, or JS_EXCEPTION. */
GCValue js_quickjs_eval_module(JSContextHandle ctx, const char *src, size_t len, const char *url, int flags)
{
    GCValue mv = JS_Eval(ctx, src, len, url, JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY | flags);
    if (JS_IsException(mv)) return mv;
    js_quickjs_set_module_url(ctx, JS_VALUE_GET_MODULE_HANDLE(mv), url);
    return JS_EvalFunction(ctx, mv);
}

void js_quickjs_set_module_url(JSContextHandle ctx, JSModuleDefHandle m, const char *url)
{
    GCValue meta = JS_GetImportMeta(ctx, m);
    if (JS_IsObject(meta)) {
        JS_SetPropertyStr(ctx, meta, "url", JS_NewString(ctx, url));
        /* (import.meta.resolve, importmap.js) */
        GCValue fn = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyberMetaResolve");
        if (JS_IsFunction(ctx, fn)) {
            GCValue args[2] = { meta, JS_NewString(ctx, url) };
            GCValue r = JS_Call(ctx, fn, JS_UNDEFINED, 2, args);
            if (JS_IsException(r)) JS_GetException(ctx);
        }
    }
    else if (JS_IsException(meta)) JS_GetException(ctx);
}

/* Run one page script (classic, global): the timeout, the profile entry and
 * the timers and jobs it leaves due, as for every script of a page.  `i` and
 * `script_count` name it in logs.  Returns whether it completed. */
bool js_quickjs_exec_script(JSContextHandle ctx, const char *script, size_t script_len, int i,
                            int script_count, bool pump, const char *module_url) {
    if (!SAFE_VALID(ctx)) ctx = g_js_context;
    bool ok = false;
    const size_t MAX_EXEC_SCRIPT_SIZE = 64 * 1024 * 1024; /* 64 MiB safety limit */
    if (!script || script_len == 0) {
        platform_log(LOG_LEVEL_WARN, "js_quickjs",
            "[EXEC] Script %d is empty or NULL, skipping", i);
        return false;
    }

    if (script_len > MAX_EXEC_SCRIPT_SIZE) {
        platform_log(LOG_LEVEL_WARN, "js_quickjs",
            "[EXEC] Script %d is %zu bytes, exceeds %zu byte safety limit, skipping",
            i, script_len, MAX_EXEC_SCRIPT_SIZE);
        fprintf(stderr, "[js_quickjs] SKIP script %d size=%zu > limit=%zu\n",
                i, script_len, MAX_EXEC_SCRIPT_SIZE);
        fflush(stderr);
        return false;
    }

    char filename[64];
    snprintf(filename, sizeof(filename), "<script_%d>", i);
    /* Sheets downloaded meanwhile go into the cache now, which starts
     * their web fonts downloading well before the first layout. */
    css_layout_install_prefetched_sheets();

    log_to_file("js_quickjs", "Executing script %d: %zu bytes", i, script_len);
    platform_log(LOG_LEVEL_INFO, "js_quickjs",
        "[EXEC] Executing script %d: %zu bytes", i, script_len);
    if (!getenv("CYBER_QUIET")) fprintf(stderr, "[js_quickjs] >>> EVAL script %d/%d size=%zu\n",
            i, script_count, script_len);
    fflush(stderr);

    // Limit per-script wall-clock time. Large application bundles can enter
    // long-running initialization loops; this prevents them from blocking
    // the whole pipeline. The limit scales with script size.
    struct js_exec_timeout_state timeout_state;
    clock_gettime(CLOCK_MONOTONIC, &timeout_state.start);
    timeout_state.limit_seconds = 10.0 + (script_len / (1024.0 * 1024.0)) * 4.0;
    if (timeout_state.limit_seconds > 120.0) timeout_state.limit_seconds = 120.0;
    /* (a test run's: how long a heavy test takes depends on what runs beside it) */
    const char *script_limit = cyber_getenv("CYBER_SCRIPT_LIMIT_S");
    if (script_limit) timeout_state.limit_seconds = atof(script_limit);
    JS_SetInterruptHandler(JS_GetRuntime(ctx), js_exec_timeout_handler, &timeout_state);

    // Reset diagnostic for property-on-undefined errors
    g_last_undefined_prop[0] = '\0';

    // Debug: dump executed scripts to disk so exception stack frames
    // (which carry original line numbers) can be mapped to real source.
    if (CYBER_ENV(CYBER_T_DUMP_SCRIPTS)) {
        char dump_name[64];
        snprintf(dump_name, sizeof(dump_name), "exec_script_%d.js", i);
        FILE *df = fopen(dump_name, "wb");
        if (df) {
            fwrite(script, 1, script_len, df);
            fclose(df);
        }
    }

    // Execute script directly. Domain-specific string patches are not
    // applied; custom-element upgrade and missing standard APIs are
    // implemented in the browser layer instead.
    //
    // Functions are compiled lazily, on their first call: most of a large
    // bundle never runs during a load.  (The skip scan registers every name
    // a skipped body uses, so functions nested in it capture the enclosing
    // bindings, not fresh ones: the closure bug that once forced eager
    // compiling, test_lazy_conformance_suite's ce-shim-flags.)  CYBER_LAZY=0
    // compiles every function up front.
    int eval_flags = module_url ? JS_EVAL_TYPE_MODULE : JS_EVAL_TYPE_GLOBAL;
    {
        const char *lz = cyber_getenv("CYBER_LAZY");
        if (lz && lz[0] == '0') eval_flags |= JS_EVAL_FLAG_NO_LAZY;
    }
    char evname[64];
    snprintf(evname, sizeof(evname), "eval-script-%d (%zu KB)",
             i, script_len / 1024);
    CP_BEGIN_CAT(evname, "js");
    /* A classic script compiled before (code_cache.h) runs from its bytecode,
     * unparsed. */
    GCValue cached = module_url ? JS_UNDEFINED : code_cache_lookup(ctx, script, script_len);
    GCValue result = module_url
        ? js_quickjs_eval_module(ctx, script, script_len, module_url, eval_flags & ~JS_EVAL_TYPE_MODULE)
        : !JS_IsUndefined(cached) ? JS_EvalFunction(ctx, cached)
        : JS_Eval(ctx, script, script_len, filename, eval_flags);
    CP_END(evname);

    // Clear the interrupt handler so later operations (pumping timers, GC)
    // are not subject to the per-script deadline.
    JS_SetInterruptHandler(JS_GetRuntime(ctx), NULL, NULL);

    if (JS_IsException(result)) {
        char log_msg[64];
        snprintf(log_msg, sizeof(log_msg), "[EXEC] Script %d threw exception: %%s", i);
        js_quickjs_log_exception(ctx, "js_quickjs", log_msg, true);
    } else {
        ok = true;
        platform_log(LOG_LEVEL_INFO, "js_quickjs",
            "[EXEC] Script %d executed successfully", i);

    }
    if (!getenv("CYBER_QUIET")) fprintf(stderr, "[js_quickjs] <<< EVAL script %d/%d result=%s\n",
            i, script_count, JS_IsException(result) ? "exception" : "ok");
    fflush(stderr);

    // Drain both timers and pending Promise jobs after each script so that
    // fetch()/XHR .then() chains and player bootstrap callbacks run.
    if (pump) {
        CP_SCOPE("pump-after-script");
        js_quickjs_pump_timers_and_jobs();
    }
    /* A module's evaluation is a promise: an error anywhere in its graph
     * rejects it, reported as a classic script's exception is. */
    if (module_url && ok && JS_IsObject(result) &&
        JS_PromiseState(ctx, result) == JS_PROMISE_REJECTED) {
        JS_Throw(ctx, JS_PromiseResult(ctx, result));
        js_quickjs_log_exception(ctx, "js_quickjs", "[EXEC] Module threw exception: %s", true);
        ok = false;
    }

    // NOTE: we intentionally do NOT restore/clobber Node.prototype mutation
    // methods here.  The ShadyDOM (webcomponents-sd.js) polyfill wraps them
    // and maintains the shadow tree; re-binding the raw C functions would
    // destroy its wrappers.  The polyfill reaches the native implementations
    // through the __shady_native_* aliases it captures itself.

    // Run a GC cycle after every script to prevent handle exhaustion /
    // memory pressure when many large scripts execute in sequence.
    // NOTE: disabled during script execution because the compacting GC can
    // invalidate closure references that capture C functions.
    // JS_RunGC(JS_GetRuntime(ctx));
    return ok;
}

bool js_quickjs_exec_scripts(const char **scripts, const size_t *script_lens, 
                             int script_count, const char *html,
                             JsExecResult *out_result) {
    log_to_file("js_quickjs", "js_quickjs_exec_scripts called, script_count=%d", script_count);
    
    if (!scripts || script_count <= 0 || !out_result) {
        log_to_file("js_quickjs", "Invalid arguments");
        return false;
    }
    
    // NOTE: We do NOT reset any state between script executions.
    // In a real browser, multiple <script> tags in the same HTML document
    // share the same global context and state accumulates across executions.
    // This allows later scripts to access variables/objects set up by earlier scripts.
    
    // Clear output
    memset(out_result, 0, sizeof(JsExecResult));
    out_result->status = JS_EXEC_ERROR;
    
    // Use global runtime and context (initialized once in android_main)
    if (!SAFE_VALID(g_js_runtime) || !SAFE_VALID(g_js_context)) {
        log_to_file("js_quickjs", "Global runtime/context not initialized");
        return false;
    }
    
    JSContextHandle ctx = g_js_context;
    
    log_to_file("js_quickjs", "Using global runtime=%u, context=%u", SAFE_HANDLE(g_js_runtime), SAFE_HANDLE(g_js_context));

    // Parse the full HTML and populate the DOM tree in JS.
    // This replaces the hardcoded minimal skeleton with the actual page structure,
    // allowing scripts to find real elements via getElementById/querySelector.
    HtmlDocument *doc = NULL;
    if (html && strlen(html) > 0) {
        {
            GCValue global = JS_GetGlobalObject(ctx);
            GCValue js_doc = JS_GetPropertyStr(ctx, global, "document");
            if (!JS_IsUndefined(js_doc) && !JS_IsNull(js_doc)) {
                if (html_populate_js_document_from_html(ctx, js_doc, html, strlen(html))) {
                    platform_log(LOG_LEVEL_INFO, "js_quickjs",
                        "Full DOM populated from parsed HTML (%u nodes)", g_dom.live);

                    /* Diagnostic: does the server-rendered masthead survive
                     * the parse+populate step? (CYBER_DIAG_POPULATE=1) */
                    if (cyber_getenv("CYBER_DIAG_POPULATE")) {
                        const char *q =
                            "var a=document.querySelector('ytd-app');"
                            "console.error('[POPULATED] masthead=' + document.querySelectorAll('ytd-masthead').length"
                            " + ' app=' + document.querySelectorAll('ytd-app').length"
                            " + ' appKids=' + (a ? a.childElementCount : -1)"
                            " + ' appFirst=' + (a && a.firstElementChild ? a.firstElementChild.tagName : 'n/a'));";
                        JS_Eval(ctx, q, strlen(q), "<diag_populated>", JS_EVAL_TYPE_GLOBAL);
                    }

                    /* CSS application is handled by the layout engine
                     * (css_layout_run) which has its own complete stylesheet
                     * collection and selector matching pipeline. */
                } else {
                    platform_log(LOG_LEVEL_WARN, "js_quickjs",
                        "Failed to populate DOM from parsed HTML");
                }
            }
        }
    }

    // Data payload scripts will execute naturally as part of the scripts array,
    // defining global variables just like in a real browser. No manual injection
    // needed.

    /* Defensive DOM normalization: ensure the root elements have style objects.
     * Some web-animations polyfills do 'prop in document.documentElement.style'
     * and crash if style is undefined. */
    {
        const char *guard = "(function(){"
            "var de=document.documentElement;"
            "if(de&&(!de.style||typeof de.style!='object')) de.style={};"
            "var b=document.body;"
            "if(b&&(!b.style||typeof b.style!='object')) b.style={};"
            "var h=document.head;"
            "if(h&&(!h.style||typeof h.style!='object')) h.style={};"
            "})();";
        GCValue guard_val = JS_Eval(ctx, guard, strlen(guard), "<dom_normalize>", JS_EVAL_TYPE_GLOBAL);
        (void)guard_val; /* GC-managed, no explicit free */
    }

    // Execute all scripts
    int success_count = 0;
    platform_log(LOG_LEVEL_INFO, "js_quickjs",
        "[EXEC] Starting execution of %d scripts", script_count);
    fprintf(stderr, "[js_quickjs] START exec loop script_count=%d\n", script_count);
    fflush(stderr);

    for (int i = 0; i < script_count; i++) {
        if (js_quickjs_exec_script(g_js_context, scripts[i], script_lens[i], i, script_count, true, NULL)) success_count++;
    }

    js_quickjs_pump_timers_and_jobs();
    log_to_file("js_quickjs", "Drained remaining timers/jobs after all scripts");

    log_to_file("js_quickjs", "All %d scripts executed", script_count);

    // Get captured URLs
    pthread_mutex_lock(&g_url_mutex);
    // BUG FIX #5: Safe string copy using memcpy with proper length validation
    out_result->captured_url_count = g_captured_url_count;
    platform_log(LOG_LEVEL_INFO, "js_quickjs", 
        "[URL_CAPTURE_SUMMARY] Total URLs captured: %d", g_captured_url_count);
    for (int i = 0; i < g_captured_url_count && i < JS_MAX_CAPTURED_URLS; i++) {
        size_t len = strlen(g_captured_urls[i]);
        if (len >= JS_MAX_URL_LEN) {
            len = JS_MAX_URL_LEN - 1;
        }
        memcpy(out_result->captured_urls[i], g_captured_urls[i], len);
        out_result->captured_urls[i][len] = '\0';
        platform_log(LOG_LEVEL_INFO, "js_quickjs", 
            "[URL_CAPTURED_%d] %s", i, out_result->captured_urls[i]);
    }
    pthread_mutex_unlock(&g_url_mutex);
    
    if (doc) {
        html_document_free(doc);
    }

    out_result->status = (success_count > 0) ? JS_EXEC_SUCCESS : JS_EXEC_ERROR;

    fprintf(stderr, "[js_quickjs] END exec success_count=%d captured=%d status=%d\n",
            success_count, out_result->captured_url_count, out_result->status);
    fflush(stderr);

    log_to_file("js_quickjs", "Finished, captured %d URLs, status=%d",
                out_result->captured_url_count, out_result->status);
    
    // NOTE: We do NOT free the context or runtime here.
    // Multiple scripts from the same HTML document share state (window, document, 
    // prototypes, global variables, etc.) and should execute in the same context.
    // 
    // The runtime is cleaned up after each download submission via js_quickjs_cleanup().
    
    log_to_file("js_quickjs", "Execution complete, returning");
    
    return out_result->status == JS_EXEC_SUCCESS;
}

// BUG FIX #4: Added parameter validation before locking mutex
int js_quickjs_get_captured_urls(char urls[][JS_MAX_URL_LEN], int max_urls) {
    if (!urls || max_urls <= 0) {
        return 0;
    }
    
    pthread_mutex_lock(&g_url_mutex);
    int count = 0;
    for (int i = 0; i < g_captured_url_count && i < max_urls && i < MAX_CAPTURED_URLS; i++) {
        strncpy(urls[i], g_captured_urls[i], JS_MAX_URL_LEN - 1);
        urls[i][JS_MAX_URL_LEN - 1] = '\0';
        count++;
    }
    pthread_mutex_unlock(&g_url_mutex);
    return count;
}


/* Android-specific implementations */
#ifdef BE_PLATFORM_ANDROID

/* Execute scripts with Android asset manager (legacy API for backward compatibility) */
bool js_quickjs_exec_scripts_android(const char **scripts, const size_t *script_lens, 
                                     int script_count, const char *html, 
                                     AAssetManager *asset_mgr,
                                     JsExecResult *out_result) {
    /* Store the asset manager for potential use by platform_asset_read */
    if (asset_mgr) {
        js_quickjs_set_asset_manager(asset_mgr);
    }
    
    /* Call the platform-agnostic version */
    return js_quickjs_exec_scripts(scripts, script_lens, script_count, html, out_result);
}

#endif /* BE_PLATFORM_ANDROID */
