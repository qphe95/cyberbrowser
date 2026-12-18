/* Auto-generated split from browser_api_impl.c */
#include "cyber_profile.h"
#include "cyber_env.h"
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <time.h>
#include <math.h>
#include <ctype.h>
#include <quickjs.h>
#include <quickjs_gc_unified.h>
#include "browser_api_impl.h"
#include "browser_api_impl_types.h"
#include "browser_api_impl_handle_helpers.h"
#include "browser_api_impl_internal.h"
#include "html_dom.h"
#include "css_parser.h"
#include "gc_value_helpers.h"
#include "platform.h"
#include "det_clock.h"
#include "layout_api.h"
#include "dom_js.h"
#include "dom_wrap.h"
#include "dom_store.h"
#include "cb_strtod.h"

/* CYBER_CE_LOG=1: per-element custom-element diagnostics (define, upgrade,
 * every callback that throws). */
static bool ce_log_enabled(void) {
    static int on = -1;
    if (on < 0) on = cyber_getenv("CYBER_CE_LOG") ? 1 : 0;
    return on;
}
// mbedtls includes for Crypto API (used by DOMException polyfill)
#include "mbedtls/md.h"

// Define macro to access private GCM functions
#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS 1

extern __thread char g_last_undefined_prop[256];
#include "mbedtls/private/gcm.h"

GCValue js_dummy_function_true(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)ctx; (void)this_val; (void)argc; (void)argv;
    return JS_TRUE;
}

// Generic dummy function that returns undefined
GCValue js_dummy_function(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)ctx; (void)this_val; (void)argc; (void)argv;
    return JS_UNDEFINED;
}

// Minimal MessagePort helper forward declarations
static GCValue js_message_port_post_message(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv);
static GCValue js_message_port_start(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv);
static GCValue js_message_port_close(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv);

// MessageChannel constructor
GCValue js_message_channel_constructor(JSContextHandle ctx, GCValue new_target, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    GCValue obj = js_create_from_ctor_proto(ctx, new_target);
    if (JS_IsException(obj))
        return JS_EXCEPTION;

    // Use the shared MessagePort.prototype so addEventListener/dispatchEvent work.
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue message_port_ctor = JS_GetPropertyStr(ctx, global, "MessagePort");
    GCValue message_port_proto = JS_GetPropertyStr(ctx, message_port_ctor, "prototype");

    GCValue port1 = JS_NewObject(ctx);
    GCValue port2 = JS_NewObject(ctx);
    if (JS_IsObject(message_port_proto)) {
        JS_SetPrototype(ctx, port1, message_port_proto);
        JS_SetPrototype(ctx, port2, message_port_proto);
    }

    JS_SetPropertyStr(ctx, port1, "onmessage", JS_NULL);
    JS_SetPropertyStr(ctx, port1, "onmessageerror", JS_NULL);
    JS_SetPropertyStr(ctx, port1, "__cyber_other", port2);
    JS_SetPropertyStr(ctx, port1, "__cyber_started", JS_TRUE);
    JS_SetPropertyStr(ctx, port1, "__cyber_closed", JS_FALSE);
    JS_SetPropertyStr(ctx, port1, "postMessage", JS_NewCFunction(ctx, js_message_port_post_message, "postMessage", 1));
    JS_SetPropertyStr(ctx, port1, "start", JS_NewCFunction(ctx, js_message_port_start, "start", 0));
    JS_SetPropertyStr(ctx, port1, "close", JS_NewCFunction(ctx, js_message_port_close, "close", 0));

    JS_SetPropertyStr(ctx, port2, "onmessage", JS_NULL);
    JS_SetPropertyStr(ctx, port2, "onmessageerror", JS_NULL);
    JS_SetPropertyStr(ctx, port2, "__cyber_other", port1);
    JS_SetPropertyStr(ctx, port2, "__cyber_started", JS_TRUE);
    JS_SetPropertyStr(ctx, port2, "__cyber_closed", JS_FALSE);
    JS_SetPropertyStr(ctx, port2, "postMessage", JS_NewCFunction(ctx, js_message_port_post_message, "postMessage", 1));
    JS_SetPropertyStr(ctx, port2, "start", JS_NewCFunction(ctx, js_message_port_start, "start", 0));
    JS_SetPropertyStr(ctx, port2, "close", JS_NewCFunction(ctx, js_message_port_close, "close", 0));

    JS_SetPropertyStr(ctx, obj, "port1", port1);
    JS_SetPropertyStr(ctx, obj, "port2", port2);
    return obj;
}

static GCValue js_message_port_post_message(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    GCValue closed_val = JS_GetPropertyStr(ctx, this_val, "__cyber_closed");
    if (JS_ToBool(ctx, closed_val)) return JS_UNDEFINED;

    GCValue other = JS_GetPropertyStr(ctx, this_val, "__cyber_other");
    if (JS_IsUndefined(other) || JS_IsNull(other)) return JS_UNDEFINED;

    GCValue onmessage = JS_GetPropertyStr(ctx, other, "onmessage");
    if (!JS_IsFunction(ctx, onmessage)) return JS_UNDEFINED;

    GCValue event = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, event, "data", argc > 0 ? argv[0] : JS_UNDEFINED);
    JS_SetPropertyStr(ctx, event, "origin", JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, event, "lastEventId", JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, event, "source", JS_NULL);
    JS_SetPropertyStr(ctx, event, "ports", JS_NewArray(ctx));

    // Bind the handler to the receiving port so |this| is correct, then
    // schedule it via setTimeout(..., 0, event) to emulate async dispatch.
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue Function = JS_GetPropertyStr(ctx, global, "Function");
    GCValue func_proto = JS_GetPropertyStr(ctx, Function, "prototype");
    GCValue bind = JS_GetPropertyStr(ctx, func_proto, "bind");
    GCValue bind_args[1] = { other };
    GCValue bound = JS_Call(ctx, bind, onmessage, 1, bind_args);
    if (!JS_IsFunction(ctx, bound)) {
        // Fall back to the unbound handler if bind fails.
        bound = onmessage;
    }

    GCValue set_timeout = JS_GetPropertyStr(ctx, global, "setTimeout");
    GCValue st_args[3] = { [0 ... (3) - 1] = GC_UNDEFINED_INIT };
    st_args[0] = bound;
    st_args[1] = JS_NewInt32(ctx, 0);
    st_args[2] = event;
    (void)JS_Call(ctx, set_timeout, global, 3, st_args);

    return JS_UNDEFINED;
}

static GCValue js_message_port_start(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    JS_SetPropertyStr(ctx, this_val, "__cyber_started", JS_TRUE);
    return JS_UNDEFINED;
}

static GCValue js_message_port_close(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    JS_SetPropertyStr(ctx, this_val, "__cyber_closed", JS_TRUE);
    JS_SetPropertyStr(ctx, this_val, "onmessage", JS_NULL);
    JS_SetPropertyStr(ctx, this_val, "__cyber_other", JS_NULL);
    return JS_UNDEFINED;
}

// Helper: create object from constructor's prototype (like js_create_from_ctor)
GCValue js_create_from_ctor_proto(JSContextHandle ctx, GCValue ctor) {
    GCValue proto = JS_GetPropertyStr(ctx, ctor, "prototype");
    if (JS_IsException(proto))
        return JS_EXCEPTION;
    GCValue obj = JS_NewObject(ctx);
    if (JS_IsException(obj))
        return JS_EXCEPTION;
    if (JS_IsObject(proto)) {
        JS_SetPrototype(ctx, obj, proto);
    }
    return obj;
}

// Constructor for Element - creates object with Element.prototype in chain
// Uses js_dom_node_class_id so DOM node data can be retrieved via JS_GetOpaqueHandle
GCValue js_element_constructor(JSContextHandle ctx, GCValue new_target, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    /* (only as what a subclass derives from) */
    if (JS_StrictEq(ctx, new_target, JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "Element")))
        return JS_ThrowTypeError(ctx, "Illegal constructor");
    GCValue obj = JS_NewObjectClass(ctx, js_dom_node_class_id);
    if (JS_IsException(obj))
        return JS_EXCEPTION;
    GCValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
    if (!JS_IsException(proto) && JS_IsObject(proto)) {
        JS_SetPrototype(ctx, obj, proto);
    }
    return obj;
}

// Stack of elements currently being upgraded. The native HTMLElement constructor
// pops the stack so super() can return the existing element as `this` instead
// of allocating a new object.
static void cyber_upgrade_stack_push(JSContextHandle ctx, GCValue el) {
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue stack = JS_GetPropertyStr(ctx, global, "__cyber_upgrade_stack");
    if (!JS_IsArray(ctx, stack)) {
        stack = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, global, "__cyber_upgrade_stack", stack);
    }
    GCValue len_val = JS_GetPropertyStr(ctx, stack, "length");
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, len_val);
    JS_SetPropertyUint32(ctx, stack, len, el);
}

static GCValue cyber_upgrade_stack_pop(JSContextHandle ctx) {
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue stack = JS_GetPropertyStr(ctx, global, "__cyber_upgrade_stack");
    if (!JS_IsArray(ctx, stack)) return JS_UNDEFINED;
    GCValue len_val = JS_GetPropertyStr(ctx, stack, "length");
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, len_val);
    if (len == 0) return JS_UNDEFINED;
    GCValue el = JS_GetPropertyUint32(ctx, stack, len - 1);
    JS_SetPropertyStr(ctx, stack, "length", JS_NewInt32(ctx, (int32_t)(len - 1)));
    return el;
}

static void cyber_upgrade_stack_clear(JSContextHandle ctx) {
    GCValue global = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, global, "__cyber_upgrade_stack", JS_NewArray(ctx));
}

/* Under-construction stack: elements whose custom-element constructor is
 * currently running.  The KvR/ES5-adapter path calls super() in the wrapper
 * class (popping the upgrade stack) and then HTMLElement.call(this) inside
 * the user constructor body; that second native call must resolve to the
 * element under construction rather than allocating a fresh object. */
static void cyber_under_construction_push(JSContextHandle ctx, GCValue el) {
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue stack = JS_GetPropertyStr(ctx, global, "__cyber_under_construction");
    if (!JS_IsArray(ctx, stack)) {
        stack = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, global, "__cyber_under_construction", stack);
    }
    GCValue len_val = JS_GetPropertyStr(ctx, stack, "length");
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, len_val);
    JS_SetPropertyUint32(ctx, stack, len, el);
}

static GCValue cyber_under_construction_peek(JSContextHandle ctx) {
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue stack = JS_GetPropertyStr(ctx, global, "__cyber_under_construction");
    if (!JS_IsArray(ctx, stack)) return JS_UNDEFINED;
    GCValue len_val = JS_GetPropertyStr(ctx, stack, "length");
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, len_val);
    if (len == 0) return JS_UNDEFINED;
    return JS_GetPropertyUint32(ctx, stack, len - 1);
}

static int cyber_under_construction_length(JSContextHandle ctx) {
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue stack = JS_GetPropertyStr(ctx, global, "__cyber_under_construction");
    if (!JS_IsArray(ctx, stack)) return 0;
    GCValue len_val = JS_GetPropertyStr(ctx, stack, "length");
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, len_val);
    return (int)len;
}

static void cyber_under_construction_truncate(JSContextHandle ctx, int len) {
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue stack = JS_GetPropertyStr(ctx, global, "__cyber_under_construction");
    if (!JS_IsArray(ctx, stack)) return;
    JS_SetPropertyStr(ctx, stack, "length", JS_NewInt32(ctx, len));
}

// Forward declaration for the per-element upgrade helper defined later.
GCValue js_cyber_upgrade_element(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv);

// ============================================================================
// Custom element reaction queue
// ============================================================================
// The HTML spec does not run custom-element constructors synchronously from
// define() or from DOM insertion.  Instead it enqueues upgrade/callback
// reactions and flushes them before returning to user script.  We approximate
// that with a global JS queue plus QuickJS's JS_EnqueueJob microtask path.

// Custom-element reactions are scoped by a stack of queue pairs, matching the
// HTML spec's CEReactions stack.  Each operation that enqueues reactions
// (customElements.define, appendChild, insertBefore, setAttribute, ...) pushes
// a frame, enqueues into it, and pops/flushes it before returning.  This lets
// nested operations (e.g. a parent constructor appending children) flush their
// own reactions before the outer operation continues.
/* (the depth and which frames exist, per realm in C: every insertion pushes and pops a frame, and as JS objects, a
 * new frame and its two arrays each time and the depth a global property, that was ~2% of a Gemini chat switch,
 * its sanitizer appending node by node. A frame is made when a reaction is queued at its depth: mat's bit) */
typedef struct { JSContextHandle ctx; int32_t depth; uint64_t mat; } CeRealm;
static __thread CeRealm g_ce_realms[256];
static __thread int g_ce_realm_n;
static CeRealm *ce_realm(JSContextHandle ctx) {
    for (int i = 0; i < g_ce_realm_n; i++) if (g_ce_realms[i].ctx == ctx) return &g_ce_realms[i];
    int i = g_ce_realm_n < 256 ? g_ce_realm_n++ : (int)(((uintptr_t)ctx >> 4) & 255);   /* (full: one taken over) */
    g_ce_realms[i].ctx = ctx;
    g_ce_realms[i].depth = 0;
    g_ce_realms[i].mat = 0;
    return &g_ce_realms[i];
}
static bool ce_mat(const CeRealm *r, int32_t d) { return d >= 64 || (r->mat >> d & 1); }

static GCValue cyber_ce_stack(JSContextHandle ctx) {
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue stack = JS_GetPropertyStr(ctx, global, "__cyber_ce_stack");
    if (!JS_IsArray(ctx, stack)) {
        stack = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, global, "__cyber_ce_stack", stack);
        /* (a realm new at this context: its frames from none; depth 0's made with its first reaction) */
        ce_realm(ctx)->mat = 0;
    }
    return stack;
}

static int32_t cyber_ce_depth(JSContextHandle ctx) {
    return ce_realm(ctx)->depth;
}

static GCValue cyber_ce_current_frame(JSContextHandle ctx) {
    GCValue stack = cyber_ce_stack(ctx);
    CeRealm *r = ce_realm(ctx);
    int32_t depth = r->depth;
    GCValue frame = ce_mat(r, depth) ? JS_GetPropertyUint32(ctx, stack, depth) : JS_UNDEFINED;
    if (!JS_IsObject(frame)) {
        frame = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, frame, "reactions", JS_NewArray(ctx));
        JS_SetPropertyStr(ctx, frame, "callbacks", JS_NewArray(ctx));
        JS_SetPropertyUint32(ctx, stack, depth, frame);
        if (depth < 64) r->mat |= 1ull << depth;
    }
    return frame;
}

static GCValue cyber_ce_reaction_queue(JSContextHandle ctx) {
    GCValue frame = cyber_ce_current_frame(ctx);
    GCValue queue = JS_GetPropertyStr(ctx, frame, "reactions");
    if (!JS_IsArray(ctx, queue)) {
        queue = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, frame, "reactions", queue);
    }
    return queue;
}

static GCValue cyber_ce_callback_queue(JSContextHandle ctx) {
    GCValue frame = cyber_ce_current_frame(ctx);
    GCValue queue = JS_GetPropertyStr(ctx, frame, "callbacks");
    if (!JS_IsArray(ctx, queue)) {
        queue = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, frame, "callbacks", queue);
    }
    return queue;
}

void js_cyber_ce_push_stack(JSContextHandle ctx) {
    CeRealm *r = ce_realm(ctx);
    r->depth++;
    if (r->depth < 64) r->mat &= ~(1ull << r->depth);
    else JS_SetPropertyUint32(ctx, cyber_ce_stack(ctx), (uint32_t)r->depth, JS_UNDEFINED);   /* (made fresh when used) */
}

void js_cyber_ce_pop_stack(JSContextHandle ctx) {
    CeRealm *r = ce_realm(ctx);
    int32_t depth = r->depth;
    if (depth > 0) {
        bool had = ce_mat(r, depth);
        if (depth < 64) r->mat &= ~(1ull << depth);
        r->depth = depth - 1;
        if (!had) return;     /* (nothing was queued in it) */
        GCValue stack = cyber_ce_stack(ctx);
        GCValue old_frame = JS_GetPropertyUint32(ctx, stack, depth);
        JS_SetPropertyUint32(ctx, stack, (uint32_t)depth, JS_UNDEFINED);

        // If the frame we are leaving still has pending reactions or callbacks,
        // merge them into the new current frame so they are not orphaned when
        // the depth changes.  This can happen when a flush is capped by the
        // max-waves safety limit before the queue is empty.
        if (JS_IsObject(old_frame)) {
            struct { const char *name; GCValue (*queue_fn)(JSContextHandle); } pairs[2] = {
                { "reactions", cyber_ce_reaction_queue },
                { "callbacks", cyber_ce_callback_queue },
            };
            for (int p = 0; p < 2; p++) {
                GCValue old_q = JS_GetPropertyStr(ctx, old_frame, pairs[p].name);
                if (JS_IsArray(ctx, old_q)) {
                    GCValue old_len_val = JS_GetPropertyStr(ctx, old_q, "length");
                    uint32_t old_len = 0;
                    JS_ToUint32(ctx, &old_len, old_len_val);
                    if (old_len > 0) {
                        GCValue new_q = pairs[p].queue_fn(ctx);
                        GCValue new_len_val = JS_GetPropertyStr(ctx, new_q, "length");
                        uint32_t new_len = 0;
                        JS_ToUint32(ctx, &new_len, new_len_val);
                        for (uint32_t i = 0; i < old_len; i++) {
                            GCValue item = JS_GetPropertyUint32(ctx, old_q, i);
                            JS_SetPropertyUint32(ctx, new_q, new_len + i, item);
                        }
                    }
                }
            }
        }
    }
}

static void cyber_ce_reaction_queue_push(JSContextHandle ctx, GCValue el) {
    GCValue upgraded = JS_GetPropertyStr(ctx, el, "__CE_upgraded");
    if (JS_ToBool(ctx, upgraded)) return;
    GCValue pending = JS_GetPropertyStr(ctx, el, "__CE_upgrade_pending");
    if (JS_ToBool(ctx, pending)) return;

    GCValue queue = cyber_ce_reaction_queue(ctx);
    GCValue len_val = JS_GetPropertyStr(ctx, queue, "length");
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, len_val);
    JS_SetPropertyUint32(ctx, queue, len, el);
    JS_SetPropertyStr(ctx, el, "__CE_upgrade_pending", JS_TRUE);
}

void js_cyber_ce_enqueue_callback(JSContextHandle ctx, GCValue elem, const char *name) {
    if (JS_IsNull(elem) || JS_IsUndefined(elem) || !JS_IsObject(elem) || !name) return;
    GCValue cb = JS_GetPropertyStr(ctx, elem, name);
    if (!JS_IsFunction(ctx, cb)) {
        GCValue pc = JS_GetPropertyStr(ctx, elem, "polymerController");
        if (!JS_IsObject(pc)) return;
        GCValue pc_cb = JS_GetPropertyStr(ctx, pc, name);
        if (!JS_IsFunction(ctx, pc_cb)) return;
        elem = pc;
        cb = pc_cb;
    }

    GCValue entry = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, entry, "elem", elem);
    JS_SetPropertyStr(ctx, entry, "name", JS_NewString(ctx, name));
    GCValue queue = cyber_ce_callback_queue(ctx);
    GCValue len_val = JS_GetPropertyStr(ctx, queue, "length");
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, len_val);
    JS_SetPropertyUint32(ctx, queue, len, entry);
}

/* (a callback reaction with its arguments: adoptedCallback(oldDocument, newDocument)) */
void js_cyber_ce_enqueue_callback_args(JSContextHandle ctx, GCValue elem, const char *name, int argc, GCValue *argv) {
    if (!JS_IsObject(elem) || !name) return;
    GCValue cb = JS_GetPropertyStr(ctx, elem, name);
    if (!JS_IsFunction(ctx, cb)) return;
    GCValue entry = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, entry, "elem", elem);
    JS_SetPropertyStr(ctx, entry, "name", JS_NewString(ctx, name));
    GCValue a = JS_NewArray(ctx);
    for (int i = 0; i < argc; i++) JS_SetPropertyUint32(ctx, a, (uint32_t)i, argv[i]);
    JS_SetPropertyStr(ctx, entry, "args", a);
    GCValue queue = cyber_ce_callback_queue(ctx);
    GCValue len_val = JS_GetPropertyStr(ctx, queue, "length");
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, len_val);
    JS_SetPropertyUint32(ctx, queue, len, entry);
}

GCValue js_cyber_ce_enqueue_upgrade(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 1) return JS_UNDEFINED;
    GCValue el = argv[0];
    if (JS_IsNull(el) || JS_IsUndefined(el) || !JS_IsObject(el)) return JS_UNDEFINED;

    GCValue node_type_val = JS_GetPropertyStr(ctx, el, "nodeType");
    int32_t node_type = 0;
    JS_ToInt32(ctx, &node_type, node_type_val);
    if (node_type != 1) return JS_UNDEFINED;

    GCValue tag_val = JS_GetPropertyStr(ctx, el, "tagName");
    const char *tag = JS_ToCString(ctx, tag_val);
    if (!tag) return JS_UNDEFINED;
    bool has_hyphen = (strchr(tag, '-') != NULL);
    JS_FreeCString(ctx, tag);
    /* (a customized built-in: an element with an is value) */
    if (has_hyphen || dom_ce_is(dom_node_of(el))) {
        cyber_ce_reaction_queue_push(ctx, el);
    }
    return JS_UNDEFINED;
}

void js_cyber_ce_enqueue_upgrade_subtree(JSContextHandle ctx, GCValue root) {
    if (JS_IsNull(root) || JS_IsUndefined(root) || !JS_IsObject(root)) return;
    GCValue node_type_val = JS_GetPropertyStr(ctx, root, "nodeType");
    int32_t node_type = 0;
    JS_ToInt32(ctx, &node_type, node_type_val);
    if (node_type != 1) return;
    cyber_ce_reaction_queue_push(ctx, root);
    GCValue child_nodes = JS_GetPropertyStr(ctx, root, "childNodes");
    if (JS_IsObject(child_nodes)) {
        GCValue len_val = JS_GetPropertyStr(ctx, child_nodes, "length");
        uint32_t len = 0;
        JS_ToUint32(ctx, &len, len_val);
        for (uint32_t i = 0; i < len; i++) {
            GCValue child = JS_GetPropertyUint32(ctx, child_nodes, i);
            js_cyber_ce_enqueue_upgrade_subtree(ctx, child);
        }
    }
}

GCValue js_cyber_ce_flush_reactions(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    GCValue global = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, global, "__cyber_ce_reaction_scheduled", JS_FALSE);
    {
        CeRealm *r_ = ce_realm(ctx);
        if (!ce_mat(r_, r_->depth)) return JS_UNDEFINED;   /* (no reaction queued at this depth) */
    }

    GCValue queue = cyber_ce_reaction_queue(ctx);
    int max_waves = 100000;
    while (max_waves-- > 0) {
        GCValue len_val = JS_GetPropertyStr(ctx, queue, "length");
        uint32_t len = 0;
        JS_ToUint32(ctx, &len, len_val);
        if (len == 0) break;

        // Shift the first element and upgrade it.  Using shift avoids
        // index invalidation when nested appendChild/insertBefore operations
        // add or remove items from the same queue.
        GCValue el = JS_GetPropertyUint32(ctx, queue, 0);
        JS_SetPropertyStr(ctx, el, "__CE_upgrade_pending", JS_FALSE);
        js_cyber_upgrade_element(ctx, JS_UNDEFINED, 1, &el);

        GCValue new_len_val = JS_GetPropertyStr(ctx, queue, "length");
        uint32_t new_len = 0;
        JS_ToUint32(ctx, &new_len, new_len_val);
        if (new_len > 0) {
            for (uint32_t i = 1; i < new_len; i++) {
                GCValue item = JS_GetPropertyUint32(ctx, queue, i);
                JS_SetPropertyUint32(ctx, queue, i - 1, item);
            }
            JS_SetPropertyStr(ctx, queue, "length", JS_NewInt32(ctx, (int32_t)(new_len - 1)));
        }
    }

    // Flush queued lifecycle callbacks for the current reaction-stack frame.
    // Process by shifting from the front so callbacks enqueued during
    // processing (e.g. a parent connectedCallback stamping shadow content that
    // triggers child connectedCallbacks) are not lost.
    GCValue cb_queue = cyber_ce_callback_queue(ctx);
    for (int wave = 0; wave < 10000; wave++) {
        GCValue len_val = JS_GetPropertyStr(ctx, cb_queue, "length");
        uint32_t len = 0;
        JS_ToUint32(ctx, &len, len_val);
        if (len == 0) break;

        // Shift the first entry off the queue.
        GCValue entry = JS_GetPropertyUint32(ctx, cb_queue, 0);
        for (uint32_t j = 1; j < len; j++) {
            GCValue item = JS_GetPropertyUint32(ctx, cb_queue, j);
            JS_SetPropertyUint32(ctx, cb_queue, j - 1, item);
        }
        JS_SetPropertyStr(ctx, cb_queue, "length", JS_NewInt32(ctx, (int32_t)(len - 1)));

        GCValue elem = JS_GetPropertyStr(ctx, entry, "elem");
        GCValue name_val = JS_GetPropertyStr(ctx, entry, "name");
        const char *name = JS_ToCString(ctx, name_val);
        if (name) {
            GCValue cb = JS_GetPropertyStr(ctx, elem, name);
            if (JS_IsFunction(ctx, cb)) {
                GCValue av = JS_GetPropertyStr(ctx, entry, "args");
                GCValue cargs[4] = { JS_UNDEFINED, JS_UNDEFINED, JS_UNDEFINED, JS_UNDEFINED };
                uint32_t cn = 0;
                if (JS_IsArray(ctx, av)) {
                    JS_ToUint32(ctx, &cn, JS_GetPropertyStr(ctx, av, "length"));
                    if (cn > 4) cn = 4;
                    for (uint32_t ai = 0; ai < cn; ai++) cargs[ai] = JS_GetPropertyUint32(ctx, av, ai);
                }
                GCValue ret = JS_Call(ctx, cb, elem, (int)cn, cargs);
                if (JS_IsException(ret)) {
                    GCValue exc = JS_GetException(ctx);
                    GCValue exc_msg = JS_GetPropertyStr(ctx, exc, "message");
                    GCValue exc_stack = JS_GetPropertyStr(ctx, exc, "stack");
                    GCValue exc_name = JS_GetPropertyStr(ctx, exc, "name");
                    GCValue tag_val = JS_GetPropertyStr(ctx, elem, "tagName");
                    const char *m = NULL, *s = NULL, *n = NULL, *tag = NULL;
                    if (!JS_IsUndefined(exc_msg) && !JS_IsNull(exc_msg)) m = JS_ToCString(ctx, exc_msg);
                    if (!JS_IsUndefined(exc_stack) && !JS_IsNull(exc_stack)) s = JS_ToCString(ctx, exc_stack);
                    if (!JS_IsUndefined(exc_name) && !JS_IsNull(exc_name)) n = JS_ToCString(ctx, exc_name);
                    if (!JS_IsUndefined(tag_val) && !JS_IsNull(tag_val)) tag = JS_ToCString(ctx, tag_val);
                    /* The first ones in full; past that a count (CYBER_CE_LOG: all). */
                    static unsigned long thrown;
                    thrown++;
                    if (thrown <= 20 || ce_log_enabled()) {
                        fprintf(stderr, "[CE-CALLBACK] %s %s threw: %s (%s)\n", tag ? tag : "?", name, m ? m : "(no message)", n ? n : "?");
                        if (m && strstr(m, "cannot read property")) {
                            fprintf(stderr, "[CE-CALLBACK] last undefined property: '%s'\n", g_last_undefined_prop);
                        }
                        if (s) {
                            fprintf(stderr, "[CE-CALLBACK] stack:\n%s\n", s);
                        }
                    } else if ((thrown & (thrown - 1)) == 0) {
                        fprintf(stderr, "[CE-CALLBACK] %lu callbacks have thrown (CYBER_CE_LOG=1 prints each)\n", thrown);
                    }
                    if (m) JS_FreeCString(ctx, m);
                    if (s) JS_FreeCString(ctx, s);
                    if (n) JS_FreeCString(ctx, n);
                    if (tag) JS_FreeCString(ctx, tag);
                }
            }
            JS_FreeCString(ctx, name);
        }
    }
    return JS_UNDEFINED;
}

// Thin wrapper so the same flush logic can be used as a QuickJS job.
static GCValue js_cyber_ce_flush_reactions_job(JSContextHandle ctx, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    return js_cyber_ce_flush_reactions(ctx, JS_UNDEFINED, 0, NULL);
}

void js_cyber_ce_schedule_flush(JSContextHandle ctx) {
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue scheduled = JS_GetPropertyStr(ctx, global, "__cyber_ce_reaction_scheduled");
    if (JS_ToBool(ctx, scheduled)) return;
    JS_SetPropertyStr(ctx, global, "__cyber_ce_reaction_scheduled", JS_TRUE);
    JS_EnqueueJob(ctx, js_cyber_ce_flush_reactions_job, 0, NULL);
}

// JSCFunction-compatible wrapper so the schedule helper can be exposed to JS
// as window.__cyber_scheduleCustomElementReactions.
GCValue js_cyber_ce_schedule_flush_wrapper(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    js_cyber_ce_schedule_flush(ctx);
    return JS_UNDEFINED;
}

// Constructor for HTMLElement - creates object with HTMLElement.prototype in chain
// Uses js_dom_node_class_id so DOM node data can be retrieved via JS_GetOpaqueHandle
// Per-upgrade budget for HTMLElement constructor calls.  Some custom-element
// constructors (e.g. heavy app shells) stamp large templates that
// allocate thousands of DOM nodes.  The emulator's JS heap cannot handle that
// without running out of memory, so we abort a single upgrade before it
// exhausts memory and mark the element as failed.  This is a generic emulator
// safeguard, not a site-specific skip list.
static int g_html_elem_ctor_count = 0;
static int g_upgrade_ctor_start = 0;
static const int g_upgrade_ctor_budget = 5000;
static int g_ce_upgrade_depth = 0;
static const int g_ce_upgrade_max_depth = 8;

int js_cyber_ce_upgrade_depth(void) {
    return g_ce_upgrade_depth;
}
/* Depth guard: CE_UPGRADE_DEPTH_GUARD() increments g_ce_upgrade_depth and
 * decrements it again when the enclosing block exits (GNU cleanup attribute). */
static inline void ce_upgrade_depth_leave(int *unused) { (void)unused; g_ce_upgrade_depth--; }
#define CE_UPGRADE_DEPTH_GUARD() \
    int ce_upgrade_depth_guard __attribute__((cleanup(ce_upgrade_depth_leave))) = g_ce_upgrade_depth++

static const char *CE_BUDGET_SENTINEL = "__CYBER_CE_BUDGET__";

GCValue js_html_element_constructor(JSContextHandle ctx, GCValue new_target, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    g_html_elem_ctor_count++;
    if (g_html_elem_ctor_count % 500 == 0) {
        /* Ask the background collector for a cycle; without one, collect
         * now. */
        if (gc_is_background()) gc_request_cycle(true);
        else JS_RunGC(JS_GetRuntime(ctx));
    }
    // Only enforce the per-upgrade budget when we are actually inside an
    // upgrade.  Ordinary `new HTMLElement()` calls outside the upgrade path
    // should not be throttled by a stale budget.
    if (g_ce_upgrade_depth > 0 && g_html_elem_ctor_count - g_upgrade_ctor_start > g_upgrade_ctor_budget) {
        // Throw a lightweight sentinel instead of a real Error object.
        // The custom-element upgrade helper catches this sentinel and treats
        // the element as partially upgraded.  Using a sentinel prevents the
        // Polymer ES5 shim from allocating ever-larger wrapped Error strings
        // when a constructor aborts.
        GCValue g = JS_GetGlobalObject(ctx);
        JS_SetPropertyStr(ctx, g, "__cyber_ce_budget_hit", JS_TRUE);
        JS_Throw(ctx, JS_NewString(ctx, CE_BUDGET_SENTINEL));
        return JS_EXCEPTION;
    }
    // If HTMLElement is called as a normal function with an existing object as
    // `this` (e.g., Babel's _wrapNativeSuper calling HTMLElement.call(el) from
    // a transpiled subclass constructor), just reuse that object. Creating a new
    // DOM node here would break the subclass's `this` binding and can corrupt
    // the internal shape chain.
    if (!JS_IsUndefined(new_target) && !JS_IsNull(new_target) &&
        JS_IsObject(new_target) && !JS_IsFunction(ctx, new_target)) {
        GCValue html_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__origHTMLElement");
        if (!JS_IsObject(html_ctor)) {
            html_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "HTMLElement");
        }
        GCValue proto = JS_GetPropertyStr(ctx, html_ctor, "prototype");
        if (!JS_IsException(proto) && JS_IsObject(proto)) {
            JS_SetPrototype(ctx, new_target, proto);
        }
        return new_target;
    }

    // If we are upgrading an existing DOMNode-backed element, reuse that object
    // as the constructed instance instead of creating a new one. This lets
    // Polymer/Closure constructors initialize __data on the actual element.
    GCValue upgrade_target = cyber_upgrade_stack_pop(ctx);
    if (!JS_IsUndefined(upgrade_target) && !JS_IsNull(upgrade_target) && JS_IsObject(upgrade_target)) {
        GCValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
        if (!JS_IsException(proto) && JS_IsObject(proto)) {
            JS_SetPrototype(ctx, upgrade_target, proto);
        }
        cyber_under_construction_push(ctx, upgrade_target);
        return upgrade_target;
    }

    /* Double-super() case: the KvR/ES5-adapter wrapper class calls super()
     * (popping the upgrade stack above), then the user constructor body runs
     * HTMLElement.call(this).  That second native call arrives as a plain
     * function call (new_target === undefined) with the upgrade stack already
     * empty; resolve it to the element under construction instead of
     * allocating a fresh, prototype-less object.  Nested `new` of an inner
     * class still takes the fresh-object path below because new_target is a
     * function there. */
    if (JS_IsUndefined(new_target) || JS_IsNull(new_target)) {
        GCValue uc = cyber_under_construction_peek(ctx);
        if (!JS_IsUndefined(uc) && !JS_IsNull(uc) && JS_IsObject(uc)) {
            return uc;
        }
        /* (a plain call, nothing under construction: an interface object is no function) */
        return JS_ThrowTypeError(ctx, "Illegal constructor");
    }
    /* (new of the interface object itself, not a defined element's class: illegal) */
    if (JS_IsFunction(ctx, new_target)) {
        GCValue nm = JS_GetPropertyStr(ctx, new_target, "name");
        GCValue cen = JS_GetPropertyStr(ctx, new_target, "__cyber_ce_name");
        if (JS_IsString(nm) && !JS_IsString(cen)) {
            const char *n = JS_ToCString(ctx, nm);
            if (n && !strncmp(n, "HTML", 4)) {
                GCValue gv = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), n);
                if (JS_StrictEq(ctx, gv, new_target))
                    return JS_ThrowTypeError(ctx, "Illegal constructor");
            }
        }
    }

    GCValue obj = JS_NewObjectClass(ctx, js_dom_node_class_id);
    if (JS_IsException(obj))
        return JS_EXCEPTION;
    GCValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
    /* (getting it threw: rethrown; not an object: HTMLElement.prototype of NewTarget's realm, WebIDL "internally create
     * a new object implementing the interface" via GetFunctionRealm) */
    if (JS_IsException(proto)) return JS_EXCEPTION;
    if (!JS_IsObject(proto) && JS_IsFunction(ctx, new_target)) {
        JSContextHandle rl = JS_GetFunctionRealmOf(ctx, new_target);
        if (rl == GC_HANDLE_NULL) rl = ctx;
        GCValue he = JS_GetPropertyStr(rl, JS_GetGlobalObject(rl), "HTMLElement");
        proto = JS_IsObject(he) ? JS_GetPropertyStr(rl, he, "prototype") : JS_UNDEFINED;
        if (JS_IsException(proto)) { JS_GetException(rl); proto = JS_UNDEFINED; }
    }
    if (JS_IsObject(proto)) {
        JS_SetPrototype(ctx, obj, proto);
    }
    /* `new Ctor()` for a defined custom element: the element itself, in the
     * realm's document (HTML 4.13.4, "HTML element constructors") */
    if (JS_IsFunction(ctx, new_target)) {
        /* (own: a subclass of a defined class is not that definition) */
        GCValue name_v = JS_GetPropertyStr(ctx, new_target, "__cyber_ce_name");
        GCValue parent = JS_GetPrototype(ctx, new_target);
        GCValue inherited = JS_IsObject(parent) ? JS_GetPropertyStr(ctx, parent, "__cyber_ce_name") : JS_UNDEFINED;
        if (JS_IsString(inherited) && JS_StrictEq(ctx, inherited, name_v)) name_v = JS_UNDEFINED;
        size_t nlen = 0;
        const char *name = JS_IsString(name_v) ? JS_ToCStringLen(ctx, &nlen, name_v) : NULL;
        GCValue doc = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "document");
        NodeId owner = dom_node_of(doc);
        GCValue ext_v = JS_IsString(name_v) ? JS_GetPropertyStr(ctx, new_target, "__cyber_ce_extends") : JS_UNDEFINED;
        size_t elen = 0;
        const char *ext = JS_IsString(ext_v) ? JS_ToCStringLen(ctx, &elen, ext_v) : NULL;
        if (name && nlen && owner) {
            NodeId el = ext && elen ? dom_create_element_str(ext, elen, owner) : dom_create_element_str(name, nlen, owner);
            if (el) {
                if (ext && elen) dom_set_ce_is(el, name, nlen);
                dom_bind(ctx, el, obj);
                dom_element_setup_wrapper(ctx, el, obj);
                if (ext && elen) JS_SetPropertyStr(ctx, obj, "__CE_upgraded", JS_TRUE);
            }
        }
        if (ext) JS_FreeCString(ctx, ext);
    }
    return obj;
}

// Static getter for observedAttributes (needed by Polymer mixin chain)
GCValue js_event_target_observed_attributes(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    return JS_NewArray(ctx);
}

// ============================================================================
// DOMException Implementation (needed for Web Animations API)
// ============================================================================


// DOMExceptionData struct is defined in browser_api_impl_types.h

JSClassID js_dom_exception_class_id = 0;

void js_dom_exception_finalizer(JSRuntimeHandle rt, GCValue val) {
    // DOMExceptionData memory is managed by GC, no manual cleanup needed
    (void)rt;
    (void)val;
}

JSClassDef js_dom_exception_class_def = {
    .class_name = "DOMException",
    .finalizer = js_dom_exception_finalizer,
};

GCValue js_dom_exception_constructor(JSContextHandle ctx, GCValue new_target, int argc, GCValue *argv) {
    DOM_EX_LOGD("DOMException constructor called");
    DOMExceptionDataHandle de = dom_exception_create();
    if (SAFE_IS_NULL(de)) return JS_ThrowTypeError(ctx, "Invalid DOM element");
    
    SAFE_SET_STR(de, DOMExceptionDataHandle, name, "Error");
    SAFE_SET(de, DOMExceptionDataHandle, code, 0);
    
    /* (undefined: the defaults, "" and "Error", Web IDL optional arguments) */
    if (argc > 0 && !JS_IsUndefined(argv[0])) {
        const char *msg = JS_ToCString(ctx, argv[0]);
        if (msg) {
            SAFE_SET_STR(de, DOMExceptionDataHandle, message, msg);
        }
    }
    
    if (argc > 1 && !JS_IsUndefined(argv[1])) {
        const char *name = JS_ToCString(ctx, argv[1]);
        if (name) {
            SAFE_SET_STR(de, DOMExceptionDataHandle, name, name);
            int code = 0;
            if (strcmp(name, "IndexSizeError") == 0) code = DOM_EXCEPTION_INDEX_SIZE_ERR;
            else if (strcmp(name, "HierarchyRequestError") == 0) code = DOM_EXCEPTION_HIERARCHY_REQUEST_ERR;
            else if (strcmp(name, "WrongDocumentError") == 0) code = DOM_EXCEPTION_WRONG_DOCUMENT_ERR;
            else if (strcmp(name, "InvalidCharacterError") == 0) code = DOM_EXCEPTION_INVALID_CHARACTER_ERR;
            else if (strcmp(name, "NoModificationAllowedError") == 0) code = DOM_EXCEPTION_NO_MODIFICATION_ALLOWED_ERR;
            else if (strcmp(name, "NotFoundError") == 0) code = DOM_EXCEPTION_NOT_FOUND_ERR;
            else if (strcmp(name, "NotSupportedError") == 0) code = DOM_EXCEPTION_NOT_SUPPORTED_ERR;
            else if (strcmp(name, "InvalidStateError") == 0) code = DOM_EXCEPTION_INVALID_STATE_ERR;
            else if (strcmp(name, "SyntaxError") == 0) code = DOM_EXCEPTION_SYNTAX_ERR;
            else if (strcmp(name, "InvalidModificationError") == 0) code = DOM_EXCEPTION_INVALID_MODIFICATION_ERR;
            else if (strcmp(name, "NamespaceError") == 0) code = DOM_EXCEPTION_NAMESPACE_ERR;
            else if (strcmp(name, "InvalidAccessError") == 0) code = DOM_EXCEPTION_INVALID_ACCESS_ERR;
            else if (strcmp(name, "TypeMismatchError") == 0) code = DOM_EXCEPTION_TYPE_MISMATCH_ERR;
            else if (strcmp(name, "SecurityError") == 0) code = DOM_EXCEPTION_SECURITY_ERR;
            else if (strcmp(name, "NetworkError") == 0) code = DOM_EXCEPTION_NETWORK_ERR;
            else if (strcmp(name, "AbortError") == 0) code = DOM_EXCEPTION_ABORT_ERR;
            else if (strcmp(name, "URLMismatchError") == 0) code = DOM_EXCEPTION_URL_MISMATCH_ERR;
            else if (strcmp(name, "QuotaExceededError") == 0) code = DOM_EXCEPTION_QUOTA_EXCEEDED_ERR;
            else if (strcmp(name, "TimeoutError") == 0) code = DOM_EXCEPTION_TIMEOUT_ERR;
            else if (strcmp(name, "InvalidNodeTypeError") == 0) code = DOM_EXCEPTION_INVALID_NODE_TYPE_ERR;
            else if (strcmp(name, "DataCloneError") == 0) code = DOM_EXCEPTION_DATA_CLONE_ERR;
            SAFE_SET(de, DOMExceptionDataHandle, code, code);
        }
    }
    
    /* (a subclass's new.target: its prototype, WebSocketError and the like) */
    GCValue nproto = JS_IsObject(new_target) ? JS_GetPropertyStr(ctx, new_target, "prototype") : JS_UNDEFINED;
    GCValue obj = JS_IsObject(nproto) ? JS_NewObjectProtoClass(ctx, nproto, js_dom_exception_class_id) : JS_NewObjectClass(ctx, js_dom_exception_class_id);
    if (JS_IsException(obj)) {
        return obj;
    }
    JS_SetOpaqueHandle(obj, de);
    return obj;
}

GCValue js_dom_exception_get_name(JSContextHandle ctx, GCValue this_val) {
    DOMExceptionDataHandle de = JS_GetOpaqueHandle2(ctx, this_val, js_dom_exception_class_id);
    if (SAFE_IS_NULL(de)) return JS_ThrowTypeError(ctx, "Invalid DOM element");
    return JS_NewString(ctx, SAFE_GET_OR(de, DOMExceptionDataHandle, name, ""));
}

GCValue js_dom_exception_get_message(JSContextHandle ctx, GCValue this_val) {
    DOMExceptionDataHandle de = JS_GetOpaqueHandle2(ctx, this_val, js_dom_exception_class_id);
    if (SAFE_IS_NULL(de)) return JS_ThrowTypeError(ctx, "Invalid DOM element");
    return JS_NewString(ctx, SAFE_GET_OR(de, DOMExceptionDataHandle, message, ""));
}

GCValue js_dom_exception_get_code(JSContextHandle ctx, GCValue this_val) {
    DOMExceptionDataHandle de = JS_GetOpaqueHandle2(ctx, this_val, js_dom_exception_class_id);
    if (SAFE_IS_NULL(de)) return JS_ThrowTypeError(ctx, "Illegal invocation");
    return JS_NewInt32(ctx, SAFE_GET_OR(de, DOMExceptionDataHandle, code, 0));
}

const JSCFunctionListEntry js_dom_exception_proto_funcs[] = {
    { .name = "name", .prop_flags = JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE, .def_type = JS_DEF_CGETSET, .magic = 0, .u = { .getset = { .get = { .getter = js_dom_exception_get_name }, .set = { .setter = NULL } } } },
    { .name = "message", .prop_flags = JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE, .def_type = JS_DEF_CGETSET, .magic = 0, .u = { .getset = { .get = { .getter = js_dom_exception_get_message }, .set = { .setter = NULL } } } },
    { .name = "code", .prop_flags = JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE, .def_type = JS_DEF_CGETSET, .magic = 0, .u = { .getset = { .get = { .getter = js_dom_exception_get_code }, .set = { .setter = NULL } } } },
};
const size_t js_dom_exception_proto_funcs_count = sizeof(js_dom_exception_proto_funcs) / sizeof(js_dom_exception_proto_funcs[0]);

// ============================================================================
// ES6+ Polyfills (C implementations)
// ============================================================================

// Object.getPrototypeOf polyfill
GCValue js_object_get_prototype_of(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 1) return JS_ThrowTypeError(ctx, "requires at least 1 argument(s)");
    
    GCValue obj = argv[0];
    if (JS_IsNull(obj) || JS_IsUndefined(obj)) {
        return JS_ThrowTypeError(ctx, "Object.getPrototypeOf called on null or undefined");
    }
    
    // Get __proto__ property
    GCValue proto = JS_GetPropertyStr(ctx, obj, "__proto__");
    return proto;
}

// Object.defineProperty implementation with correct ownership semantics
// 
// OWNERSHIP RULES for QuickJS API:
// - JS_GetPropertyStr: returns NEW value (caller must free)
// - JS_DefinePropertyValue: TAKES OWNERSHIP of the value (frees it internally)
// - JS_DefinePropertyGetSet: does NOT take ownership (dupes internally)
// - JS_NewAtom: creates atom (caller must free with JS_FreeAtom)
//
// This implementation tracks ownership explicitly to avoid leaks or double-frees.


// SAFE_FREE_VALUE is no longer needed with mark-and-sweep GC
#define SAFE_FREE_VALUE(ctx, val) do { (void)(val); } while(0)

GCValue js_object_define_property(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void) this_val;
    
    JSAtom prop_atom = 0;
    GCValue result = JS_UNDEFINED;
    
    if (argc < 3) {
        return JS_ThrowTypeError(ctx, "Object.defineProperty requires 3 arguments");
    }
    
    GCValue obj = argv[0];
    GCValue prop = argv[1];
    GCValue descriptor = argv[2];
    
    if (JS_IsNull(obj) || JS_IsUndefined(obj)) {
        return JS_ThrowTypeError(ctx, "Object.defineProperty called on null or undefined");
    }
    
    // Convert property to atom
    if (JS_IsSymbol(prop)) {
        prop_atom = JS_ValueToAtom(ctx, prop);
    } else {
        const char *prop_str = JS_ToCString(ctx, prop);
        if (!prop_str) {
            return JS_ThrowTypeError(ctx, "Object.defineProperty: invalid property key");
        }
        prop_atom = JS_NewAtom(ctx, prop_str);
    }
    
    if (prop_atom == JS_ATOM_NULL) {
        return JS_ThrowTypeError(ctx, "Object.defineProperty: invalid property atom");
    }
    
    // Get descriptor properties
    GCValue get_prop = JS_GetPropertyStr(ctx, descriptor, "get");
    GCValue set_prop = JS_GetPropertyStr(ctx, descriptor, "set");
    
    int has_get = !JS_IsException(get_prop) && !JS_IsUndefined(get_prop);
    int has_set = !JS_IsException(set_prop) && !JS_IsUndefined(set_prop);
    
    // Get flags
    GCValue writable_prop = JS_GetPropertyStr(ctx, descriptor, "writable");
    GCValue enumerable_prop = JS_GetPropertyStr(ctx, descriptor, "enumerable");
    GCValue configurable_prop = JS_GetPropertyStr(ctx, descriptor, "configurable");
    
    int writable = !JS_IsException(writable_prop) && JS_ToBool(ctx, writable_prop);
    int enumerable = !JS_IsException(enumerable_prop) && JS_ToBool(ctx, enumerable_prop);
    int configurable = !JS_IsException(configurable_prop) && JS_ToBool(ctx, configurable_prop);
    
    SAFE_FREE_VALUE(ctx, writable_prop);
    SAFE_FREE_VALUE(ctx, enumerable_prop);
    SAFE_FREE_VALUE(ctx, configurable_prop);
    
    int flags = JS_PROP_THROW;
    if (writable) flags |= JS_PROP_WRITABLE;
    if (enumerable) flags |= JS_PROP_ENUMERABLE;
    if (configurable) flags |= JS_PROP_CONFIGURABLE;
    
    int def_result = -1;
    GCValue value = JS_UNDEFINED;
    
    if (has_get || has_set) {
        // === ACCESSOR PROPERTY ===
        int acc_flags = JS_PROP_THROW;
        if (enumerable) acc_flags |= JS_PROP_ENUMERABLE;
        if (configurable) acc_flags |= JS_PROP_CONFIGURABLE;
        def_result = JS_DefinePropertyGetSet(ctx, obj, prop_atom,
            has_get ? get_prop : JS_UNDEFINED,
            has_set ? set_prop : JS_UNDEFINED,
            acc_flags);
    } else {
        // === DATA PROPERTY ===
        value = JS_GetPropertyStr(ctx, descriptor, "value");
        if (JS_IsException(value)) {
            result = JS_EXCEPTION;
            goto cleanup;
        }
        
        // JS_DefinePropertyValue TAKES OWNERSHIP of value
        def_result = JS_DefinePropertyValue(ctx, obj, prop_atom, value, flags);
        // Value is now owned by the object or freed on error, don't free it
        value = JS_UNDEFINED;
    }
    
    if (def_result < 0) {
        result = JS_EXCEPTION;
    } else {
        result = obj;
    }
    
cleanup:
    if (prop_atom) JS_FreeAtom(ctx, prop_atom);
    SAFE_FREE_VALUE(ctx, get_prop);
    SAFE_FREE_VALUE(ctx, set_prop);
    SAFE_FREE_VALUE(ctx, value);
    return result;
}


// Object.getOwnPropertyDescriptor polyfill
GCValue js_object_get_own_property_descriptor(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 2) return JS_UNDEFINED;
    
    GCValue obj = argv[0];
    const char *prop = JS_ToCString(ctx, argv[1]);
    if (!prop) return JS_UNDEFINED;
    
    JSAtom prop_atom = JS_NewAtom(ctx, prop);
    JSPropertyDescriptor desc_struct = JS_PROPERTY_DESCRIPTOR_INIT;
    int has_prop = JS_GetOwnProperty(ctx, &desc_struct, obj, prop_atom);
    JS_FreeAtom(ctx, prop_atom);
    
    if (has_prop <= 0) {
        return JS_UNDEFINED;
    }
    
    GCValue desc = JS_NewObject(ctx);
    if (desc_struct.flags & JS_PROP_GETSET) {
        JS_SetPropertyStr(ctx, desc, "get", desc_struct.getter);
        JS_SetPropertyStr(ctx, desc, "set", desc_struct.setter);
        JS_SetPropertyStr(ctx, desc, "enumerable", JS_NewBool(ctx, !!(desc_struct.flags & JS_PROP_ENUMERABLE)));
        JS_SetPropertyStr(ctx, desc, "configurable", JS_NewBool(ctx, !!(desc_struct.flags & JS_PROP_CONFIGURABLE)));
    } else {
        JS_SetPropertyStr(ctx, desc, "value", desc_struct.value);
        JS_SetPropertyStr(ctx, desc, "writable", JS_NewBool(ctx, !!(desc_struct.flags & JS_PROP_WRITABLE)));
        JS_SetPropertyStr(ctx, desc, "enumerable", JS_NewBool(ctx, !!(desc_struct.flags & JS_PROP_ENUMERABLE)));
        JS_SetPropertyStr(ctx, desc, "configurable", JS_NewBool(ctx, !!(desc_struct.flags & JS_PROP_CONFIGURABLE)));
    }
    
    return desc;
}

// Object.setPrototypeOf polyfill
GCValue js_object_set_prototype_of(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (argc < 2) return JS_ThrowTypeError(ctx, "requires at least 2 argument(s)");
    
    GCValue obj = argv[0];
    GCValue proto = argv[1];
    
    // Check for null/undefined
    if (JS_IsNull(obj) || JS_IsUndefined(obj)) {
        return JS_ThrowTypeError(ctx, "Object.setPrototypeOf called on null or undefined");
    }
    
    // Set the prototype using __proto__
    GCValue proto_key = JS_NewString(ctx, "__proto__");
    JS_SetProperty(ctx, obj, JS_ValueToAtom(ctx, proto_key), proto);

    return obj;
}

// Object.getOwnPropertySymbols polyfill - returns empty array
GCValue js_object_get_own_property_symbols(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    return JS_NewArray(ctx);
}

// Object.assign polyfill
GCValue js_object_assign(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 1) return JS_UNDEFINED;
    
    GCValue target = argv[0];
    
    for (int i = 1; i < argc; i++) {
        GCValue source = argv[i];
        if (JS_IsNull(source) || JS_IsUndefined(source)) continue;
        
        // Use Object.keys to get enumerable properties
        GCValue global = JS_GetGlobalObject(ctx);
        GCValue object_ctor = JS_GetPropertyStr(ctx, global, "Object");
        GCValue keys_func = JS_GetPropertyStr(ctx, object_ctor, "keys");
        GCValue keys = JS_Call(ctx, keys_func, JS_UNDEFINED, 1, &source);



        if (!JS_IsException(keys)) {
            GCValue len_val = JS_GetPropertyStr(ctx, keys, "length");
            uint32_t key_count = 0;
            JS_ToUint32(ctx, &key_count, len_val);

            for (uint32_t j = 0; j < key_count; j++) {
                GCValue key_val = JS_GetPropertyUint32(ctx, keys, j);
                const char *key = JS_ToCString(ctx, key_val);
                if (key) {
                    GCValue val = JS_GetPropertyStr(ctx, source, key);
                    JS_SetPropertyStr(ctx, target, key, val);
                }

            }

        }
    }
    
    return target;
}

// Reflect.construct polyfill
GCValue js_reflect_construct(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 2) return JS_ThrowTypeError(ctx, "requires at least 2 argument(s)");
    
    GCValue target = argv[0];
    GCValue args_array = argv[1];
    GCValue new_target = (argc >= 3) ? argv[2] : target;
    
    // Get length of args array
    GCValue len_val = JS_GetPropertyStr(ctx, args_array, "length");
    uint32_t args_len = 0;
    JS_ToUint32(ctx, &args_len, len_val);

    // Build arguments array
    GCValue *args = (GCValue*)malloc(sizeof(GCValue) * args_len);
    for (uint32_t i = 0; i < args_len; i++) {
        GC_SET(args[i], JS_GetPropertyUint32(ctx, args_array, i));
    }
    
    // Call constructor with the explicit new.target so that subclasses of
    // native constructors (e.g. Babel's _wrapNativeSuper) get the right
    // prototype chain.
    GCValue result = JS_CallConstructor2(ctx, target, new_target, (int)args_len, args);
    
    for (uint32_t i = 0; i < args_len; i++) {

    }
    free(args);
    
    return result;
}

// Reflect.apply polyfill
GCValue js_reflect_apply(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 3) return JS_ThrowTypeError(ctx, "requires at least 3 argument(s)");
    
    GCValue func = argv[0];
    GCValue this_arg = argv[1];
    GCValue args_array = argv[2];
    
    // Get length of args array
    GCValue args_len_val = JS_GetPropertyStr(ctx, args_array, "length");
    uint32_t args_len = 0;
    JS_ToUint32(ctx, &args_len, args_len_val);

    // Build arguments array
    GCValue *args = (GCValue*)malloc(sizeof(GCValue) * args_len);
    for (uint32_t i = 0; i < args_len; i++) {
        GC_SET(args[i], JS_GetPropertyUint32(ctx, args_array, i));
    }
    
    // Call function
    GCValue result = JS_Call(ctx, func, this_arg, (int)args_len, args);
    
    for (uint32_t i = 0; i < args_len; i++) {

    }
    free(args);
    
    return result;
}

// Reflect.has polyfill
GCValue js_reflect_has(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 2) return JS_ThrowTypeError(ctx, "requires at least 2 argument(s)");
    
    GCValue target = argv[0];
    const char *prop = JS_ToCString(ctx, argv[1]);
    if (!prop) return JS_FALSE;
    
    JSAtom prop_atom = JS_NewAtom(ctx, prop);
    int has_prop = JS_HasProperty(ctx, target, prop_atom);
    JS_FreeAtom(ctx, prop_atom);
    
    return JS_NewBool(ctx, has_prop);
}

// Promise.prototype.finally polyfill
GCValue js_promise_finally(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (argc < 1 || !JS_IsObject(this_val)) return JS_ThrowTypeError(ctx, "requires object and at least 1 argument");
    
    GCValue on_finally = argv[0];
    
    // Create the finally handler
    GCValue handler = JS_NewCFunction(ctx, js_dummy_function, "finally_handler", 0);
    
    // Call .then with the handler
    GCValue then_method = JS_GetPropertyStr(ctx, this_val, "then");
    GCValue args[2] = { handler, handler };
    GCValue result = JS_Call(ctx, then_method, this_val, 2, args);


    return result;
}

// String.prototype.includes polyfill
GCValue js_string_includes(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    const char *str = JS_ToCString(ctx, this_val);
    if (!str) return JS_FALSE;
    
    if (argc < 1) {
        return JS_FALSE;
    }
    
    const char *search = JS_ToCString(ctx, argv[0]);
    if (!search) {
        return JS_FALSE;
    }
    
    int32_t start = 0;
    if (argc > 1) {
        JS_ToInt32(ctx, &start, argv[1]);
    }
    
    // Adjust start position
    size_t str_len = strlen(str);
    if (start < 0) start = 0;
    if ((size_t)start > str_len) start = (int32_t)str_len;
    
    // Search for substring
    const char *found = strstr(str + start, search);
    
    
    return JS_NewBool(ctx, found != NULL);
}

// Array.prototype.includes polyfill
GCValue js_array_includes(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (argc < 1) return JS_FALSE;
    
    GCValue search_element = argv[0];
    int32_t from_index = 0;
    if (argc > 1) {
        JS_ToInt32(ctx, &from_index, argv[1]);
    }
    
    GCValue len_val = JS_GetPropertyStr(ctx, this_val, "length");
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, len_val);

    if (from_index < 0) {
        from_index = (int32_t)len + from_index;
        if (from_index < 0) from_index = 0;
    }
    
    for (uint32_t i = (uint32_t)from_index; i < len; i++) {
        GCValue elem = JS_GetPropertyUint32(ctx, this_val, i);
        int is_equal = JS_StrictEq(ctx, elem, search_element);

        if (is_equal) return JS_TRUE;
    }
    
    return JS_FALSE;
}

// Array.from polyfill
GCValue js_array_from(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 1) return JS_NewArray(ctx);
    
    GCValue array_like = argv[0];
    uint32_t len = 0;
    
    GCValue len_val2 = JS_GetPropertyStr(ctx, array_like, "length");
    if (JS_ToUint32(ctx, &len, len_val2)) {


        return JS_NewArray(ctx);
    }

    GCValue result = JS_NewArray(ctx);
    for (uint32_t i = 0; i < len; i++) {
        GCValue val = JS_GetPropertyUint32(ctx, array_like, i);
        JS_SetPropertyUint32(ctx, result, i, val);
    }
    
    return result;
}

// ============================================================================
// Map Polyfill Implementation
// ============================================================================

// MapData struct is defined in browser_api_impl_types.h

JSClassID js_map_class_id = 0;

void js_map_finalizer(JSRuntimeHandle rt, GCValue val) {
    // MapData memory is managed by GC, no manual cleanup needed
    (void)rt;
    (void)val;
}

void js_map_mark(JSRuntimeHandle rt, GCValue val, JS_MarkFunc *mark_func) {
    GCHandle map_handle = JS_GetOpaqueHandle(val, js_map_class_id);
    if (map_handle == GC_HANDLE_NULL) return;
    mark_func(rt, map_handle);
    MapData *map = (MapData *)gc_deref(map_handle);
    if (!map) return;
    JS_MarkValue(rt, map->entries, mark_func);
}

JSClassDef js_map_class_def = {
    .class_name = "Map",
    .finalizer = js_map_finalizer,
    .gc_mark   = js_map_mark,
};

GCValue js_map_constructor(JSContextHandle ctx, GCValue new_target, int argc, GCValue *argv) {
    MapDataHandle map = map_data_create(ctx);
    if (SAFE_IS_NULL(map)) return JS_ThrowTypeError(ctx, "Invalid Map object");
    
    GCValue obj = JS_NewObjectClass(ctx, js_map_class_id);
    JS_SetOpaqueHandle(obj, map);
    return obj;
}

GCValue js_map_set(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    MapDataHandle map = JS_GetOpaqueHandle2(ctx, this_val, js_map_class_id);
    if (SAFE_IS_NULL(map) || argc < 2) return JS_ThrowTypeError(ctx, "Map requires 2 arguments");
    
    const char *key = JS_ToCString(ctx, argv[0]);
    if (!key) return JS_ThrowTypeError(ctx, "Invalid key");
    
    // Check if key exists
    GCValue entries = SAFE_GET_OR(map, MapDataHandle, entries, JS_NULL);
    GCValue existing = JS_GetPropertyStr(ctx, entries, key);
    int exists = !JS_IsUndefined(existing);

    if (!exists) SAFE_SET(map, MapDataHandle, size, SAFE_GET_OR(map, MapDataHandle, size, 0) + 1);
    
    JS_SetPropertyStr(ctx, entries, key, argv[1]);
    
    return this_val;
}

GCValue js_map_get(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    MapDataHandle map = JS_GetOpaqueHandle2(ctx, this_val, js_map_class_id);
    if (SAFE_IS_NULL(map) || argc < 1) return JS_ThrowTypeError(ctx, "Map requires at least 1 argument");
    
    const char *key = JS_ToCString(ctx, argv[0]);
    if (!key) return JS_ThrowTypeError(ctx, "Invalid key");
    
    GCValue entries = SAFE_GET_OR(map, MapDataHandle, entries, JS_NULL);
    GCValue val = JS_GetPropertyStr(ctx, entries, key);
    
    return val;
}

GCValue js_map_has(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    MapDataHandle map = JS_GetOpaqueHandle2(ctx, this_val, js_map_class_id);
    if (SAFE_IS_NULL(map) || argc < 1) return JS_ThrowTypeError(ctx, "Map requires at least 1 argument");
    
    const char *key = JS_ToCString(ctx, argv[0]);
    if (!key) return JS_ThrowTypeError(ctx, "Invalid key");
    
    GCValue entries = SAFE_GET_OR(map, MapDataHandle, entries, JS_NULL);
    GCValue val = JS_GetPropertyStr(ctx, entries, key);
    
    int exists = !JS_IsUndefined(val);

    return JS_NewBool(ctx, exists);
}

GCValue js_map_delete(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    MapDataHandle map = JS_GetOpaqueHandle2(ctx, this_val, js_map_class_id);
    if (SAFE_IS_NULL(map) || argc < 1) return JS_ThrowTypeError(ctx, "Map requires at least 1 argument");
    
    const char *key = JS_ToCString(ctx, argv[0]);
    if (!key) return JS_ThrowTypeError(ctx, "Invalid key");
    
    GCValue entries = SAFE_GET_OR(map, MapDataHandle, entries, JS_NULL);
    GCValue val = JS_GetPropertyStr(ctx, entries, key);
    int exists = !JS_IsUndefined(val);

    if (exists) {
        GCValue undefined = JS_UNDEFINED;
        JS_SetPropertyStr(ctx, entries, key, undefined);
        SAFE_SET(map, MapDataHandle, size, SAFE_GET_OR(map, MapDataHandle, size, 0) - 1);
    }
    
    return JS_NewBool(ctx, exists);
}

GCValue js_map_clear(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    MapDataHandle map = JS_GetOpaqueHandle2(ctx, this_val, js_map_class_id);
    if (SAFE_IS_NULL(map)) return JS_ThrowTypeError(ctx, "Invalid Map object");

    SAFE_SET(map, MapDataHandle, entries, JS_NewObject(ctx));
    SAFE_SET(map, MapDataHandle, size, 0);
    
    return JS_UNDEFINED;
}

GCValue js_map_get_size(JSContextHandle ctx, GCValue this_val) {
    MapDataHandle map = JS_GetOpaqueHandle2(ctx, this_val, js_map_class_id);
    if (SAFE_IS_NULL(map)) return JS_ThrowTypeError(ctx, "Invalid Map object");
    return JS_NewInt32(ctx, SAFE_GET_OR(map, MapDataHandle, size, 0));
}

// Helper: create an array of [key, value] pairs from a Map's entries object
GCValue js_map_entries_array(JSContextHandle ctx, GCValue this_val) {
    MapDataHandle map = JS_GetOpaqueHandle2(ctx, this_val, js_map_class_id);
    if (SAFE_IS_NULL(map)) return JS_ThrowTypeError(ctx, "Invalid Map object");
    
    GCValue entries_obj = SAFE_GET_OR(map, MapDataHandle, entries, JS_NULL);
    
    // Get Object.keys(entries_obj)
    GCValue global_obj = JS_GetGlobalObject(ctx);
    GCValue object_ctor = JS_GetPropertyStr(ctx, global_obj, "Object");
    GCValue keys_fn = JS_GetPropertyStr(ctx, object_ctor, "keys");
    GCValue keys = JS_Call(ctx, keys_fn, JS_UNDEFINED, 1, &entries_obj);
    if (JS_IsException(keys)) return JS_EXCEPTION;
    
    GCValue array = JS_NewArray(ctx);
    if (JS_IsException(array)) return JS_EXCEPTION;
    
    int len = 0;
    GCValue len_val = JS_GetPropertyStr(ctx, keys, "length");
    JS_ToInt32(ctx, &len, len_val);
    
    for (int i = 0; i < len; i++) {
        GCValue key_val = JS_GetPropertyUint32(ctx, keys, i);
        const char *key = JS_ToCString(ctx, key_val);
        if (!key) continue;
        
        GCValue val = JS_GetPropertyStr(ctx, entries_obj, key);
        
        GCValue pair = JS_NewArray(ctx);
        JS_SetPropertyUint32(ctx, pair, 0, key_val);
        JS_SetPropertyUint32(ctx, pair, 1, val);
        JS_SetPropertyUint32(ctx, array, i, pair);
    }
    
    return array;
}

GCValue js_map_entries(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    GCValue array = js_map_entries_array(ctx, this_val);
    if (JS_IsException(array)) return JS_EXCEPTION;
    
    // Return array[Symbol.iterator]()
    GCValue iterator_sym_eval = JS_Eval(ctx, "Symbol.iterator", 15, "<symbol>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(iterator_sym_eval) || JS_IsUndefined(iterator_sym_eval)) return JS_EXCEPTION;
    GCValue iterator_fn = JS_GetProperty(ctx, array, JS_ValueToAtom(ctx, iterator_sym_eval));
    if (JS_IsException(iterator_fn) || !JS_IsFunction(ctx, iterator_fn)) return JS_EXCEPTION;
    GCValue iterator = JS_Call(ctx, iterator_fn, array, 0, NULL);
    return iterator;
}

GCValue js_map_keys(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    MapDataHandle map = JS_GetOpaqueHandle2(ctx, this_val, js_map_class_id);
    if (SAFE_IS_NULL(map)) return JS_ThrowTypeError(ctx, "Invalid Map object");
    
    GCValue entries_obj = SAFE_GET_OR(map, MapDataHandle, entries, JS_NULL);
    GCValue global_obj = JS_GetGlobalObject(ctx);
    GCValue object_ctor = JS_GetPropertyStr(ctx, global_obj, "Object");
    GCValue keys_fn = JS_GetPropertyStr(ctx, object_ctor, "keys");
    GCValue keys = JS_Call(ctx, keys_fn, JS_UNDEFINED, 1, &entries_obj);
    
    // Return keys[Symbol.iterator]()
    GCValue iterator_sym_eval = JS_Eval(ctx, "Symbol.iterator", 15, "<symbol>", JS_EVAL_TYPE_GLOBAL);
    if (!JS_IsException(iterator_sym_eval) && !JS_IsUndefined(iterator_sym_eval)) {
        JSAtom iterator_atom = JS_ValueToAtom(ctx, iterator_sym_eval);
        GCValue iterator_fn = JS_GetProperty(ctx, keys, iterator_atom);
        if (!JS_IsException(iterator_fn) && JS_IsFunction(ctx, iterator_fn)) {
            GCValue iterator = JS_Call(ctx, iterator_fn, keys, 0, NULL);
            return iterator;
        }
    }
    return JS_EXCEPTION;
}

GCValue js_map_values(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    MapDataHandle map = JS_GetOpaqueHandle2(ctx, this_val, js_map_class_id);
    if (SAFE_IS_NULL(map)) return JS_ThrowTypeError(ctx, "Invalid Map object");
    
    GCValue entries_obj = SAFE_GET_OR(map, MapDataHandle, entries, JS_NULL);
    GCValue global_obj = JS_GetGlobalObject(ctx);
    GCValue object_ctor = JS_GetPropertyStr(ctx, global_obj, "Object");
    GCValue keys_fn = JS_GetPropertyStr(ctx, object_ctor, "keys");
    GCValue keys = JS_Call(ctx, keys_fn, JS_UNDEFINED, 1, &entries_obj);
    
    GCValue array = JS_NewArray(ctx);
    int len = 0;
    GCValue len_val = JS_GetPropertyStr(ctx, keys, "length");
    JS_ToInt32(ctx, &len, len_val);
    
    for (int i = 0; i < len; i++) {
        GCValue key_val = JS_GetPropertyUint32(ctx, keys, i);
        const char *key = JS_ToCString(ctx, key_val);
        if (!key) continue;
        GCValue val = JS_GetPropertyStr(ctx, entries_obj, key);
        JS_SetPropertyUint32(ctx, array, i, val);
    }
    
    // Return array[Symbol.iterator]()
    GCValue iterator_sym_eval = JS_Eval(ctx, "Symbol.iterator", 15, "<symbol>", JS_EVAL_TYPE_GLOBAL);
    if (!JS_IsException(iterator_sym_eval) && !JS_IsUndefined(iterator_sym_eval)) {
        JSAtom iterator_atom = JS_ValueToAtom(ctx, iterator_sym_eval);
        GCValue iterator_fn = JS_GetProperty(ctx, array, iterator_atom);
        if (!JS_IsException(iterator_fn) && JS_IsFunction(ctx, iterator_fn)) {
            GCValue iterator = JS_Call(ctx, iterator_fn, array, 0, NULL);
            return iterator;
        }
    }
    return JS_EXCEPTION;
}

const JSCFunctionListEntry js_map_proto_funcs[] = {
    JS_CFUNC_DEF("set", 2, js_map_set),
    JS_CFUNC_DEF("get", 1, js_map_get),
    JS_CFUNC_DEF("has", 1, js_map_has),
    JS_CFUNC_DEF("delete", 1, js_map_delete),
    JS_CFUNC_DEF("clear", 0, js_map_clear),
    JS_CGETSET_DEF("size", js_map_get_size, NULL),
    JS_CFUNC_DEF("entries", 0, js_map_entries),
    JS_CFUNC_DEF("keys", 0, js_map_keys),
    JS_CFUNC_DEF("values", 0, js_map_values),
};
const size_t js_map_proto_funcs_count = sizeof(js_map_proto_funcs) / sizeof(js_map_proto_funcs[0]);

extern JSClassID js_xhr_class_id;
extern JSClassID js_video_class_id;
extern GCValue js_xhr_constructor(JSContextHandle ctx, GCValue new_target, int argc, GCValue *argv);
extern GCValue js_video_constructor(JSContextHandle ctx, GCValue new_target, int argc, GCValue *argv);
extern GCValue js_fetch(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv);
extern const JSCFunctionListEntry js_xhr_proto_funcs[];
extern const JSCFunctionListEntry js_video_proto_funcs[];
extern const size_t js_xhr_proto_funcs_count;
extern const size_t js_video_proto_funcs_count;

// Class IDs for new APIs
JSClassID js_shadow_root_class_id = 0;
JSClassID js_animation_class_id = 0;
JSClassID js_keyframe_effect_class_id = 0;
JSClassID js_font_face_class_id = 0;
JSClassID js_font_face_set_class_id = 0;
JSClassID js_custom_element_registry_class_id = 0;
JSClassID js_mutation_observer_class_id = 0;
JSClassID js_resize_observer_class_id = 0;
JSClassID js_intersection_observer_class_id = 0;
JSClassID js_performance_class_id = 0;
JSClassID js_performance_entry_class_id = 0;
JSClassID js_performance_observer_class_id = 0;
JSClassID js_performance_timing_class_id = 0;
JSClassID js_dom_rect_class_id = 0;
JSClassID js_dom_rect_read_only_class_id = 0;
JSClassID js_media_source_class_id = 0;
JSClassID js_source_buffer_class_id = 0;
JSClassID js_date_class_id = 0;

// ============================================================================
// Event Implementation
// ============================================================================

JSClassID js_event_class_id = 0;
JSClassID js_custom_event_class_id = 0;
JSClassID js_mouse_event_class_id = 0;
JSClassID js_focus_event_class_id = 0;

// ============================================================================
// ServiceWorker API Class IDs
// ============================================================================
JSClassID js_service_worker_container_class_id = 0;
JSClassID js_service_worker_registration_class_id = 0;
JSClassID js_service_worker_class_id = 0;

// ============================================================================
// ============================================================================
// Custom Elements API Implementation
// ============================================================================

// CustomElementRegistryData struct is defined in browser_api_impl_types.h

void js_custom_element_registry_finalizer(JSRuntimeHandle rt, GCValue val) {
    // CustomElementRegistryData memory is managed by GC, no manual cleanup needed
    (void)rt;
    (void)val;
}

void js_custom_element_registry_mark(JSRuntimeHandle rt, GCValue val,
                                     JS_MarkFunc *mark_func) {
    GCHandle reg_handle = JS_GetOpaqueHandle(val, js_custom_element_registry_class_id);
    if (reg_handle == GC_HANDLE_NULL) return;

    /* Keep the registry data object alive. */
    mark_func(rt, reg_handle);

    CustomElementRegistryData *reg = (CustomElementRegistryData *)gc_deref(reg_handle);
    if (!reg) return;

    /* Mark the JS object that stores tag-name -> constructor mappings. */
    JS_MarkValue(rt, reg->registry, mark_func);
}

JSClassDef js_custom_element_registry_class_def = {
    .class_name = "CustomElementRegistry",
    .finalizer = js_custom_element_registry_finalizer,
    .gc_mark   = js_custom_element_registry_mark,
};

/* (the names defined, for :defined; a custom element is one with a hyphen) */
static char *g_ce_names[1024];
static int g_ce_n;
extern JSContextHandle g_js_context;
static bool ce_defined_hook(NodeId el)
{
    const char *t = dom_tag_name(el);
    if (!t || !strchr(t, '-')) return true;
    /* (not a custom element name: another namespace's element, or one of the reserved hyphenated names: uncustomized,
     * so defined, HTML "valid custom element name") */
    if (dom_ns(el) != DOM_NS_HTML) return true;
    static const char *const reserved[] = { "annotation-xml", "color-profile", "font-face", "font-face-src", "font-face-uri",
                                            "font-face-format", "font-face-name", "missing-glyph" };
    for (size_t k = 0; k < sizeof reserved / sizeof reserved[0]; k++) if (!strcasecmp(reserved[k], t)) return true;
    bool named = false;
    for (int k = 0; k < g_ce_n && !named; k++) if (!strcasecmp(g_ce_names[k], t)) named = true;
    if (!named) return false;
    /* (a document with no browsing context: no registry, never upgraded) */
    {
        extern JSContextHandle frame_api_ctx_of_doc(NodeId doc, char *base, size_t cap);
        NodeId od = dom_owner(el);
        bool bc = false;
        static JSContextHandle main_ctx_;
        static NodeId main_doc_;
        if (g_js_context != GC_HANDLE_NULL && (main_ctx_ != g_js_context || !dom_valid(main_doc_))) { main_ctx_ = g_js_context; main_doc_ = dom_node_of(JS_GetPropertyStr(g_js_context, JS_GetGlobalObject(g_js_context), "document")); }
        if (g_js_context != GC_HANDLE_NULL && od == main_doc_) bc = true;
        else { char b_[8]; if (frame_api_ctx_of_doc(od, b_, sizeof b_)) bc = true; }
        if (!bc) return false;
    }
    return true;
}

// customElements.define(name, constructor, options)
GCValue js_custom_elements_define(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (argc < 2) {
        return JS_ThrowTypeError(ctx, "define requires at least 2 arguments");
    }
    
    const char *name = JS_ToCString(ctx, argv[0]);
    if (!name) return JS_ThrowTypeError(ctx, "Invalid name");
    
    platform_log(LOG_LEVEL_INFO, "customElements", "define called with name='%s' (argc=%d)", name, argc);
    if (ce_log_enabled()) fprintf(stderr, "[CE-DEFINE] name='%s' argc=%d\n", name, argc);
    
    // Validate name format (must contain hyphen)
    // NOTE: Relaxed for browser emulation - some scripts may pass invalid names
    // and expect them to be silently ignored or caught internally.
    if (strchr(name, '-') == NULL) {
        platform_log(LOG_LEVEL_WARN, "customElements", "Ignoring invalid custom element name: '%s'", name);
        return JS_UNDEFINED;
    }
    
    // Store in registry (the this_val should be the customElements object)
    JS_SetPropertyStr(ctx, this_val, name, argv[1]);
    {
        extern bool (*g_dom_ce_defined)(NodeId el);
        g_dom_ce_defined = ce_defined_hook;
        if (g_ce_n < 1024) g_ce_names[g_ce_n++] = strdup(name);
        /* (the elements of that name: styled again, :defined now theirs) */
        for (uint32_t sl = 1; sl < g_dom.count; sl++) {
            if (g_dom.kind[sl] != DOM_K_ELEMENT) continue;
            NodeId el = dom_id_of(sl);
            const char *tn = dom_tag_name(el);
            if (tn && !strcasecmp(tn, name)) dom_mark_dirty(el, DOMF_DIRTY_ATTR);
        }
    }
    /* and the name on the constructor, for `new Ctor()` (the definition
     * whose constructor is new.target; HTML 4.13.4 "HTML element constructors") */
    if (JS_IsFunction(ctx, argv[1]))
        JS_DefinePropertyValueStr(ctx, argv[1], "__cyber_ce_name", JS_NewString(ctx, name),
                                  JS_PROP_CONFIGURABLE);
    /* (a definition that watches style: CSSOM writes tell it) */
    if (JS_IsFunction(ctx, argv[1])) {
        extern bool g_ce_observes_style;
        GCValue list = JS_GetPropertyStr(ctx, argv[1], "observedAttributes");
        if (JS_IsException(list)) { JS_GetException(ctx); list = JS_UNDEFINED; }
        if (JS_IsObject(list)) {
            uint32_t n = 0;
            JS_ToUint32(ctx, &n, JS_GetPropertyStr(ctx, list, "length"));
            for (uint32_t i = 0; i < n && i < 4096 && !g_ce_observes_style; i++) {
                const char *s = JS_ToCString(ctx, JS_GetPropertyUint32(ctx, list, i));
                if (s) { if (!strcmp(s, "style")) g_ce_observes_style = true; JS_FreeCString(ctx, s); }
            }
        }
    }

    // Enqueue upgrade reactions for any existing elements of this tag name.
    // The spec pushes a CEReactions stack frame while define() runs and flushes
    // it before returning, so nested DOM operations (e.g. constructors that
    // stamp shadow DOM) get their reactions processed in the right order.
    js_cyber_ce_push_stack(ctx);
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue enqueue_all = JS_GetPropertyStr(ctx, global, "__cyber_enqueueUpgradeAll");
    if (!JS_IsUndefined(enqueue_all) && !JS_IsNull(enqueue_all) && JS_IsFunction(ctx, enqueue_all)) {
        GCValue args[1] = { JS_NewString(ctx, name) };
        GCValue result = JS_Call(ctx, enqueue_all, global, 1, args);
        (void)result;
    }
    js_cyber_ce_flush_reactions(ctx, JS_UNDEFINED, 0, NULL);
    js_cyber_ce_pop_stack(ctx);

    return JS_UNDEFINED;
}

// customElements.get(name)
GCValue js_custom_elements_get(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (argc < 1) return JS_UNDEFINED;
    
    const char *name = JS_ToCString(ctx, argv[0]);
    if (!name) return JS_UNDEFINED;
    
    GCValue ctor = JS_GetPropertyStr(ctx, this_val, name);
    
    
    if (JS_IsUndefined(ctor)) {
        return JS_UNDEFINED;
    }
    return ctor;
}

// customElements.whenDefined(name)
GCValue js_custom_elements_when_defined(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    // Return a resolved promise
    return js_create_empty_resolved_promise(ctx);
}

// Custom-element upgrade: run the registered constructor against the existing
// DOM element.  The webcomponents ES5 shim wraps `customElements.get()` so it
// returns the user constructor (b); the actual registered class (g) is stored
// on the registry and accessible via `__origGet`.  We construct g directly so
// super() resolves to the native HTMLElement and returns the existing element.
// Constructors that throw are marked failed and skipped, just like a real
// browser would skip a custom element with a throwing constructor.
GCValue js_cyber_upgrade_element(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 1) return JS_UNDEFINED;
    GCValue el = argv[0];
    if (JS_IsNull(el) || JS_IsUndefined(el) || !JS_IsObject(el)) return JS_UNDEFINED;

    if (g_ce_upgrade_depth >= g_ce_upgrade_max_depth) {
        GCValue tagv = JS_GetPropertyStr(ctx, el, "tagName");
        const char *tag = JS_ToCString(ctx, tagv);
        fprintf(stderr, "[CE-UPGRADE] depth-limit skip %s\n", tag ? tag : "?"); fflush(stderr);
        JS_SetPropertyStr(ctx, el, "__CE_upgraded", JS_TRUE);
        JS_FreeCString(ctx, tag);
        return el;
    }
    CE_UPGRADE_DEPTH_GUARD();

    GCValue upgraded = JS_GetPropertyStr(ctx, el, "__CE_upgraded");
    if (JS_ToBool(ctx, upgraded)) return JS_UNDEFINED;

    GCValue node_type_val = JS_GetPropertyStr(ctx, el, "nodeType");
    int32_t node_type = 0;
    JS_ToInt32(ctx, &node_type, node_type_val);
    if (node_type != 1) return JS_UNDEFINED;

    /* (HTML "look up a custom element definition": none outside the HTML namespace; an element of a document
     * without a browsing context has no registry, so no definition (a template's contents, createHTMLDocument's)) */
    bool no_bc_ = false;
    {
        NodeId en_ = dom_node_of(el);
        if (en_ && dom_ns(en_) != DOM_NS_HTML) return JS_UNDEFINED;
        NodeId od_ = en_ ? dom_owner(en_) : DOM_NULL;
        if (od_) {
            GCValue rd_ = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "document");
            if (dom_node_of(rd_) != od_) {
                GCValue ow_ = dom_js_existing(od_);
                if (JS_IsObject(ow_)) {
                    GCValue dv_ = JS_GetPropertyStr(ctx, ow_, "defaultView");
                    if (JS_IsException(dv_)) JS_GetException(ctx);
                    else if (JS_IsNull(dv_) || JS_IsUndefined(dv_)) no_bc_ = true;
                }
            }
        }
    }
    GCValue tag_val = JS_GetPropertyStr(ctx, el, "tagName");
    const char *tag = JS_ToCString(ctx, tag_val);
    if (!tag) return JS_UNDEFINED;
    /* (a customized built-in: its is value names the definition, which must extend its local name) */
    NodeId is_node = dom_node_of(el);
    const char *is_val = is_node ? dom_ce_is(is_node) : NULL;
    if (is_val) {
        const char *ln_ = dom_local_name(is_node);
        bool have_ctor = false;
        GCValue ce_ = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "customElements");
        GCValue gf_ = JS_IsObject(ce_) ? JS_GetPropertyStr(ctx, ce_, "get") : JS_UNDEFINED;
        if (JS_IsFunction(ctx, gf_)) {
            GCValue a_ = JS_NewString(ctx, is_val);
            GCValue c_ = JS_Call(ctx, gf_, ce_, 1, &a_);
            if (JS_IsException(c_)) JS_GetException(ctx);
            else if (JS_IsFunction(ctx, c_)) {
                GCValue ex_ = JS_GetPropertyStr(ctx, c_, "__cyber_ce_extends");
                const char *exs = JS_IsString(ex_) ? JS_ToCString(ctx, ex_) : NULL;
                have_ctor = exs && ln_ && !strcmp(exs, ln_);
                if (exs) JS_FreeCString(ctx, exs);
            }
        }
        if (!have_ctor) { JS_FreeCString(ctx, tag); return JS_UNDEFINED; }
        JS_FreeCString(ctx, tag);
        tag = JS_ToCString(ctx, JS_NewString(ctx, is_val));
        if (!tag) return JS_UNDEFINED;
    } else if (!strchr(tag, '-')) { JS_FreeCString(ctx, tag); return JS_UNDEFINED; }

    char name_lc[128];
    size_t len = strlen(tag);
    if (len >= sizeof(name_lc)) len = sizeof(name_lc) - 1;
    for (size_t i = 0; i < len; i++) name_lc[i] = (char)tolower((unsigned char)tag[i]);
    name_lc[len] = '\0';

    // Skip elements whose constructors are known to hit missing APIs and
    // abort the process before we have implemented those standards.
    // (Previously skipped custom-style/iron-iconset-svg/yt-page-navigation-progress/ytd-masthead;
    // those standards are now implemented, so the list is empty.)
    static const char *skip_tags[] = { NULL };
    for (size_t i = 0; i < sizeof(skip_tags)/sizeof(skip_tags[0]); i++) {
        if (!skip_tags[i]) continue;
        if (strcmp(name_lc, skip_tags[i]) == 0) {
            fprintf(stderr, "[CE-UPGRADE] skipping %s\n", name_lc);
            JS_SetPropertyStr(ctx, el, "__CE_upgraded", JS_TRUE);
            JS_FreeCString(ctx, tag);
            return el;
        }
    }

    GCValue global = JS_GetGlobalObject(ctx);
    GCValue custom_elements = JS_GetPropertyStr(ctx, global, "customElements");
    if (JS_IsUndefined(custom_elements) || JS_IsNull(custom_elements) || !JS_IsObject(custom_elements)) {
        JS_FreeCString(ctx, tag);
        return JS_UNDEFINED;
    }

    GCValue ctor = JS_UNDEFINED;
    /* (scoped registries, once a page has made one: the element's registry's definition, platform_api.js
     * __cyberScopedCE; null, none (no upgrade); undefined, the window's registry as before) */
    GCValue scoped_ = JS_GetPropertyStr(ctx, global, "__cyberScopedCE");
    if (JS_IsFunction(ctx, scoped_)) {
        GCValue sc_ = JS_Call(ctx, scoped_, global, 1, &el);
        if (JS_IsException(sc_)) { JS_GetException(ctx); sc_ = JS_UNDEFINED; }
        if (JS_IsNull(sc_)) { JS_FreeCString(ctx, tag); return JS_UNDEFINED; }
        if (JS_IsFunction(ctx, sc_)) ctor = sc_;
    }
    /* (no browsing context and no scoped registry's definition: none) */
    if (no_bc_ && !JS_IsFunction(ctx, ctor)) { JS_FreeCString(ctx, tag); return JS_UNDEFINED; }

    // Use the original C get() to retrieve the actual registered class (g),
    // not the ES5 shim's user-constructor wrapper (b).
    GCValue get_fn = JS_IsFunction(ctx, ctor) ? JS_UNDEFINED : JS_GetPropertyStr(ctx, custom_elements, "__origGet");
    if (!JS_IsUndefined(get_fn) && !JS_IsNull(get_fn) && JS_IsFunction(ctx, get_fn)) {
        GCValue args[1] = { JS_NewString(ctx, name_lc) };
        ctor = JS_Call(ctx, get_fn, custom_elements, 1, args);
    }
    if (JS_IsUndefined(ctor) || JS_IsNull(ctor) || !JS_IsFunction(ctx, ctor)) {
        // Fallback to public get() for non-shim pages.
        get_fn = JS_GetPropertyStr(ctx, custom_elements, "get");
        if (!JS_IsUndefined(get_fn) && !JS_IsNull(get_fn) && JS_IsFunction(ctx, get_fn)) {
            GCValue args[1] = { JS_NewString(ctx, name_lc) };
            ctor = JS_Call(ctx, get_fn, custom_elements, 1, args);
        }
    }
    if (JS_IsUndefined(ctor) || JS_IsNull(ctor) || !JS_IsFunction(ctx, ctor)) {
        JS_FreeCString(ctx, tag);
        return JS_UNDEFINED;
    }

    // Remove Polymer's disable-upgrade guard before running the constructor.
    GCValue disable_args[1] = { JS_NewString(ctx, "disable-upgrade") };
    js_element_remove_attribute(ctx, el, 1, disable_args);

    // Set the element's prototype to the custom class prototype.
    GCValue proto = JS_GetPropertyStr(ctx, ctor, "prototype");
    if (!JS_IsException(proto) && JS_IsObject(proto)) {
        JS_SetPrototype(ctx, el, proto);
    }

    // Run the registered constructor with the existing element on the upgrade
    // stack. The native HTMLElement constructor pops the stack and returns the
    // existing element as `this`, so the user constructor body runs against the
    // real DOM-backed object.
    //
    // NOTE: window.HTMLElement must NOT be swapped to the native constructor
    // for the duration of the constructor run.  YouTube's custom-elements
    // fast-shim replaces window.HTMLElement with a JS function that implements
    // the e/f construction protocol (consume `e` on upgrade, `new a` on user
    // construction), and page ES5 classes capture that function in
    // module-scoped variables (var M = HTMLElement).  Swapping the global to
    // the native ctor makes some HTMLElement.call sites bypass the shim while
    // captured sites still run it, desynchronising the shared e/f flags; the
    // shim then takes its `new a` path mid-upgrade and constructs the wrapper
    // class recursively until stack overflow.  Leaving the shim in place
    // matches Chrome: super() reaches our native ctor (upgrade stack pop) and
    // every HTMLElement.call is handled by the shim's JS protocol.
    bool ctor_ok = false;
    bool budget_exceeded = false;
    if (g_ce_upgrade_depth == 1) {
        // Start the per-upgrade constructor budget at the outermost upgrade.
        // Nested upgrades share this budget so the whole tree is throttled.
        g_upgrade_ctor_start = g_html_elem_ctor_count;
    }
    // Clear the budget-hit flag before running the constructor and check it
    // afterwards.  The flag lets us recognise a budget abort even though the
    // Polymer ES5 adapter wraps the thrown value in many layers of
    // "Constructing <tag>: ..." messages.
    JS_SetPropertyStr(ctx, global, "__cyber_ce_budget_hit", JS_FALSE);
    JS_SetPropertyStr(ctx, global, "__cyber_first_real_error", JS_NULL);
    JS_SetPropertyStr(ctx, global, "__cyber_ce_in_ctor", JS_TRUE);
    /* Mark the element as upgraded BEFORE running the constructor, matching the
     * HTML spec: an element's custom element state becomes "custom" before its
     * constructor is invoked, and a throwing constructor leaves it "failed"
     * (never retried).  Without this, a re-entrant upgrade triggered while the
     * constructor is still running (template stamping synchronously upgrades
     * children and flushes the reaction queue, or a nested define) would run
     * the constructor a second time on the same element; the second run's
     * _initializeProperties then trips over the non-configurable monomer
     * forwarding accessors the first run already defined on the element,
     * throwing "could not delete property". */
    JS_SetPropertyStr(ctx, el, "__CE_upgraded", JS_TRUE);
    cyber_upgrade_stack_push(ctx, el);
    int uc_len_before = cyber_under_construction_length(ctx);
    GCValue ctor_ret = JS_CallConstructor(ctx, ctor, 0, NULL);
    cyber_under_construction_truncate(ctx, uc_len_before);
    JS_SetPropertyStr(ctx, global, "__cyber_ce_in_ctor", JS_FALSE);
    GCValue budget_hit_val = JS_GetPropertyStr(ctx, global, "__cyber_ce_budget_hit");
    bool budget_hit = JS_ToBool(ctx, budget_hit_val);
    if (JS_IsException(ctor_ret) || budget_hit) {
        if (budget_hit) {
            budget_exceeded = true;
            fprintf(stderr, "[CE-UPGRADE] %s partial upgrade: constructor budget reached\n", name_lc);
            if (JS_IsException(ctor_ret)) JS_GetException(ctx);
        } else {
            GCValue exc = JS_GetException(ctx);
            GCValue exc_msg = JS_GetPropertyStr(ctx, exc, "message");
            char msg_buf[512] = "(none)";
            if (!JS_IsUndefined(exc_msg) && !JS_IsNull(exc_msg)) {
                const char *m = JS_ToCString(ctx, exc_msg);
                if (m) {
                    snprintf(msg_buf, sizeof(msg_buf), "%s", m);
                    JS_FreeCString(ctx, m);
                }
            }
            GCValue exc_stack = JS_GetPropertyStr(ctx, exc, "stack");
            char stack_buf[512] = "";
            if (!JS_IsUndefined(exc_stack) && !JS_IsNull(exc_stack)) {
                const char *s = JS_ToCString(ctx, exc_stack);
                if (s) {
                    strncpy(stack_buf, s, sizeof(stack_buf) - 1);
                    stack_buf[sizeof(stack_buf) - 1] = '\0';
                }
            }
            if (ce_log_enabled()) fprintf(stderr, "[CE-UPGRADE] %s user ctor threw: %s | stack: %s\n", name_lc, msg_buf, stack_buf);
            JS_SetPropertyStr(ctx, el, "__CE_failed", JS_TRUE);
            /* (HTML "upgrade an element": its exception reported) */
            GCValue rep_ = JS_GetPropertyStr(ctx, global, "reportError");
            if (JS_IsFunction(ctx, rep_)) { GCValue rr_ = JS_Call(ctx, rep_, global, 1, &exc); if (JS_IsException(rr_)) JS_GetException(ctx); }
        }
        cyber_upgrade_stack_pop(ctx);
        cyber_upgrade_stack_clear(ctx);
    } else if (JS_IsObject(ctor_ret) && !JS_StrictEq(ctx, ctor_ret, el)) {
        /* (the constructor's result not the element: a TypeError, reported; the element failed) */
        JS_SetPropertyStr(ctx, el, "__CE_failed", JS_TRUE);
        cyber_upgrade_stack_pop(ctx);
        cyber_upgrade_stack_clear(ctx);
        JS_ThrowTypeError(ctx, "Failed to construct a custom element: the constructor did not return the element.");
        GCValue exc = JS_GetException(ctx);
        GCValue rep_ = JS_GetPropertyStr(ctx, global, "reportError");
        if (JS_IsFunction(ctx, rep_)) { GCValue rr_ = JS_Call(ctx, rep_, global, 1, &exc); if (JS_IsException(rr_)) JS_GetException(ctx); }
    } else {
        ctor_ok = true;
        /* (a form-associated one upgraded disabled: its formDisabledCallback) */
        extern void dom_face_scan(JSContextHandle ctx, NodeId root);
        dom_face_scan(ctx, dom_node_of(el));
    }

    /* Trace the prototype chain for the CE-construction blocker
     * (b.createElement undefined at KvR-generated constructors). */
    if (CYBER_ENV(CYBER_T_UPGRADE) &&
        (strstr(name_lc, "masthead") || strstr(name_lc, "ytd-app") ||
         strstr(name_lc, "ytd-watch") || strstr(name_lc, "yt-img"))) {
        GCValue ce = JS_GetPropertyStr(ctx, el, "createElement");
        GCValue proto2 = JS_GetPropertyStr(ctx, el, "__proto__");
        if (JS_IsUndefined(proto2) || JS_IsNull(proto2)) proto2 = JS_GetPropertyStr(ctx, el, "prototype");
        GCValue ce2 = JS_GetPropertyStr(ctx, proto2, "createElement");
        fprintf(stderr, "[TRACE-UP] %s ctor_ok=%d el.createElement=%s proto.createElement=%s\n",
                name_lc, ctor_ok ? 1 : 0,
                JS_IsFunction(ctx, ce) ? "function" : "MISSING",
                JS_IsFunction(ctx, ce2) ? "function" : "MISSING");
        fflush(stderr);
    }

    if (ce_log_enabled()) {
        GCValue sr = JS_GetPropertyStr(ctx, el, "shadowRoot");
        GCValue sr_children = JS_GetPropertyStr(ctx, sr, "children");
        GCValue sr_len = JS_GetPropertyStr(ctx, sr_children, "length");
        int32_t sr_n = 0; JS_ToInt32(ctx, &sr_n, sr_len);
        fprintf(stderr, "[CE-UPGRADE] %s ctor_ok=%d shadowRoot=%s children=%d\n",
                name_lc, ctor_ok ? 1 : 0,
                JS_IsObject(sr) ? "yes" : "no", sr_n);
    }

    /* __CE_upgraded was already set before the constructor ran (see above). */

    // Fire connectedCallback if the element is already connected and the
    // constructor succeeded.
    GCValue is_connected = JS_GetPropertyStr(ctx, el, "isConnected");
    bool connected = JS_ToBool(ctx, is_connected);
    if (ce_log_enabled())
        fprintf(stderr, "[CE-UPGRADE] %s ctor_ok=%d isConnected=%d\n", name_lc, ctor_ok ? 1 : 0, connected ? 1 : 0);
    // Enqueue connectedCallback instead of calling it synchronously.  This
    // lets callbacks that were enqueued during the constructor (e.g. children
    // moved into a newly created shadow root) run before the parent callback,
    // matching the reaction-queue ordering that Polymer apps rely on.
    if (ctor_ok && connected) {
        js_cyber_ce_enqueue_callback(ctx, el, "connectedCallback");
        if (ce_log_enabled()) fprintf(stderr, "[CE-UPGRADE] %s enqueued connectedCallback\n", name_lc);
    }

    JS_FreeCString(ctx, tag);
    return el;
}

// ============================================================================
// Web Animations API Implementation
// ============================================================================

// AnimationData and KeyFrameEffectData structs are defined in browser_api_impl_types.h

void js_animation_finalizer(JSRuntimeHandle rt, GCValue val) {
    // AnimationData memory is managed by GC, no manual cleanup needed
    (void)rt;
    (void)val;
}

void js_animation_mark(JSRuntimeHandle rt, GCValue val, JS_MarkFunc *mark_func) {
    GCHandle anim_handle = JS_GetOpaqueHandle(val, js_animation_class_id);
    if (anim_handle == GC_HANDLE_NULL) return;
    mark_func(rt, anim_handle);
    AnimationData *anim = (AnimationData *)gc_deref(anim_handle);
    if (!anim) return;
    JS_MarkValue(rt, anim->onfinish, mark_func);
    JS_MarkValue(rt, anim->effect, mark_func);
}

void js_keyframe_effect_finalizer(JSRuntimeHandle rt, GCValue val) {
    // KeyFrameEffectData memory is managed by GC, no manual cleanup needed
    (void)rt;
    (void)val;
}

void js_keyframe_effect_mark(JSRuntimeHandle rt, GCValue val, JS_MarkFunc *mark_func) {
    GCHandle effect_handle = JS_GetOpaqueHandle(val, js_keyframe_effect_class_id);
    if (effect_handle == GC_HANDLE_NULL) return;
    mark_func(rt, effect_handle);
    KeyFrameEffectData *effect = (KeyFrameEffectData *)gc_deref(effect_handle);
    if (!effect) return;
    JS_MarkValue(rt, effect->target, mark_func);
    JS_MarkValue(rt, effect->keyframes, mark_func);
}

JSClassDef js_animation_class_def = {
    .class_name = "Animation",
    .finalizer = js_animation_finalizer,
    .gc_mark   = js_animation_mark,
};

JSClassDef js_keyframe_effect_class_def = {
    .class_name = "KeyframeEffect",
    .finalizer = js_keyframe_effect_finalizer,
    .gc_mark   = js_keyframe_effect_mark,
};

// Animation constructor
GCValue js_animation_constructor(JSContextHandle ctx, GCValue new_target, int argc, GCValue *argv) {
    AnimationDataHandle anim = animation_create(ctx);
    if (SAFE_IS_NULL(anim)) return JS_ThrowTypeError(ctx, "Invalid Animation");
    
    if (argc > 0) {
        SAFE_SET(anim, AnimationDataHandle, effect, argv[0]);
        // Try to get duration from effect
        if (JS_IsObject(argv[0])) {
            GCValue duration_val = JS_GetPropertyStr(ctx, argv[0], "duration");
            double duration;
            if (!JS_IsException(duration_val) && !JS_ToFloat64(ctx, &duration, duration_val)) {
                SAFE_SET(anim, AnimationDataHandle, duration, duration);
            }

        }
    }
    
    GCValue obj = JS_NewObjectClass(ctx, js_animation_class_id);
    JS_SetOpaqueHandle(obj, anim);
    return obj;
}

// Animation.prototype.play()
GCValue js_animation_play(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    AnimationDataHandle anim = JS_GetOpaqueHandle2(ctx, this_val, js_animation_class_id);
    if (SAFE_IS_NULL(anim)) return JS_ThrowTypeError(ctx, "Invalid Animation");
    SAFE_SET(anim, AnimationDataHandle, play_state, 1);
    return JS_UNDEFINED;
}

// Animation.prototype.pause()
GCValue js_animation_pause(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    AnimationDataHandle anim = JS_GetOpaqueHandle2(ctx, this_val, js_animation_class_id);
    if (SAFE_IS_NULL(anim)) return JS_ThrowTypeError(ctx, "Invalid Animation");
    SAFE_SET(anim, AnimationDataHandle, play_state, 2);
    return JS_UNDEFINED;
}

// Animation.prototype.finish()
GCValue js_animation_finish(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    AnimationDataHandle anim = JS_GetOpaqueHandle2(ctx, this_val, js_animation_class_id);
    if (SAFE_IS_NULL(anim)) return JS_ThrowTypeError(ctx, "Invalid Animation");
    SAFE_SET(anim, AnimationDataHandle, play_state, 3);
    SAFE_SET(anim, AnimationDataHandle, current_time, SAFE_GET_OR(anim, AnimationDataHandle, duration, 0.0));
    
    // Call onfinish callback if set
    GCValue onfinish = SAFE_GET_OR(anim, AnimationDataHandle, onfinish, JS_NULL);
    if (!JS_IsNull(onfinish) && JS_IsFunction(ctx, onfinish)) {
        JS_Call(ctx, onfinish, this_val, 0, NULL);
    }
    return JS_UNDEFINED;
}

// Animation.prototype.cancel()
GCValue js_animation_cancel(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    AnimationDataHandle anim = JS_GetOpaqueHandle2(ctx, this_val, js_animation_class_id);
    if (SAFE_IS_NULL(anim)) return JS_ThrowTypeError(ctx, "Invalid Animation");
    SAFE_SET(anim, AnimationDataHandle, play_state, 0);
    SAFE_SET(anim, AnimationDataHandle, current_time, 0);
    return JS_UNDEFINED;
}

// Animation.prototype.reverse()
GCValue js_animation_reverse(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    return JS_UNDEFINED;
}

// Animation.playState getter
GCValue js_animation_get_play_state(JSContextHandle ctx, GCValue this_val) {
    AnimationDataHandle anim = JS_GetOpaqueHandle2(ctx, this_val, js_animation_class_id);
    if (SAFE_IS_NULL(anim)) return JS_ThrowTypeError(ctx, "Invalid Animation");
    return JS_NewString(ctx, animation_play_state_string(anim));
}

// Animation.currentTime getter
GCValue js_animation_get_current_time(JSContextHandle ctx, GCValue this_val) {
    AnimationDataHandle anim = JS_GetOpaqueHandle2(ctx, this_val, js_animation_class_id);
    if (SAFE_IS_NULL(anim)) return JS_ThrowTypeError(ctx, "Invalid Animation");
    return JS_NewFloat64(ctx, SAFE_GET_OR(anim, AnimationDataHandle, current_time, 0.0));
}

// Animation.effect getter
GCValue js_animation_get_effect(JSContextHandle ctx, GCValue this_val) {
    AnimationDataHandle anim = JS_GetOpaqueHandle2(ctx, this_val, js_animation_class_id);
    if (SAFE_IS_NULL(anim)) return JS_ThrowTypeError(ctx, "Invalid Animation");
    GCValue effect = SAFE_GET_OR(anim, AnimationDataHandle, effect, JS_NULL);
    if (JS_IsNull(effect)) return JS_NULL;
    return effect;
}

// Animation.onfinish getter/setter
GCValue js_animation_get_onfinish(JSContextHandle ctx, GCValue this_val) {
    AnimationDataHandle anim = JS_GetOpaqueHandle2(ctx, this_val, js_animation_class_id);
    if (SAFE_IS_NULL(anim)) return JS_ThrowTypeError(ctx, "Invalid Animation");
    return SAFE_GET_OR(anim, AnimationDataHandle, onfinish, JS_NULL);
}

GCValue js_animation_set_onfinish(JSContextHandle ctx, GCValue this_val, GCValue val) {
    AnimationDataHandle anim = JS_GetOpaqueHandle2(ctx, this_val, js_animation_class_id);
    if (SAFE_IS_NULL(anim)) return JS_ThrowTypeError(ctx, "Invalid Animation");

    SAFE_SET(anim, AnimationDataHandle, onfinish, val);
    return JS_UNDEFINED;
}

const JSCFunctionListEntry js_animation_proto_funcs[] = {
    JS_CFUNC_DEF("play", 0, js_animation_play),
    JS_CFUNC_DEF("pause", 0, js_animation_pause),
    JS_CFUNC_DEF("finish", 0, js_animation_finish),
    JS_CFUNC_DEF("cancel", 0, js_animation_cancel),
    JS_CFUNC_DEF("reverse", 0, js_animation_reverse),
    JS_CGETSET_DEF("playState", js_animation_get_play_state, NULL),
    JS_CGETSET_DEF("currentTime", js_animation_get_current_time, NULL),
    JS_CGETSET_DEF("effect", js_animation_get_effect, NULL),
    JS_CGETSET_DEF("onfinish", js_animation_get_onfinish, js_animation_set_onfinish),
};
const size_t js_animation_proto_funcs_count = sizeof(js_animation_proto_funcs) / sizeof(js_animation_proto_funcs[0]);

// KeyframeEffect constructor
GCValue js_keyframe_effect_constructor(JSContextHandle ctx, GCValue new_target, int argc, GCValue *argv) {
    KeyFrameEffectDataHandle effect = keyframe_effect_create();
    if (SAFE_IS_NULL(effect)) return JS_ThrowTypeError(ctx, "Invalid Effect");
    
    if (argc > 0) {
        SAFE_SET(effect, KeyFrameEffectDataHandle, target, argv[0]);
    }
    if (argc > 1) {
        SAFE_SET(effect, KeyFrameEffectDataHandle, keyframes, argv[1]);
    }
    if (argc > 2 && JS_IsObject(argv[2])) {
        GCValue duration_val = JS_GetPropertyStr(ctx, argv[2], "duration");
        double duration;
        if (!JS_IsException(duration_val) && !JS_ToFloat64(ctx, &duration, duration_val)) {
            SAFE_SET(effect, KeyFrameEffectDataHandle, duration, duration);
        }

        GCValue easing_val = JS_GetPropertyStr(ctx, argv[2], "easing");
        const char *easing = JS_ToCString(ctx, easing_val);
        if (easing) {
            SAFE_SET_STR(effect, KeyFrameEffectDataHandle, easing, easing);
        }

    }
    
    GCValue obj = JS_NewObjectClass(ctx, js_keyframe_effect_class_id);
    JS_SetOpaqueHandle(obj, effect);
    return obj;
}

// KeyframeEffect.target getter
GCValue js_keyframe_effect_get_target(JSContextHandle ctx, GCValue this_val) {
    KeyFrameEffectDataHandle effect = JS_GetOpaqueHandle2(ctx, this_val, js_keyframe_effect_class_id);
    if (SAFE_IS_NULL(effect)) return JS_ThrowTypeError(ctx, "Invalid Effect");
    GCValue target = SAFE_GET_OR(effect, KeyFrameEffectDataHandle, target, JS_NULL);
    if (JS_IsNull(target)) return JS_NULL;
    return target;
}

// KeyframeEffect.duration getter
GCValue js_keyframe_effect_get_duration(JSContextHandle ctx, GCValue this_val) {
    KeyFrameEffectDataHandle effect = JS_GetOpaqueHandle2(ctx, this_val, js_keyframe_effect_class_id);
    if (SAFE_IS_NULL(effect)) return JS_ThrowTypeError(ctx, "Invalid Effect");
    return JS_NewFloat64(ctx, SAFE_GET_OR(effect, KeyFrameEffectDataHandle, duration, 0.0));
}

const JSCFunctionListEntry js_keyframe_effect_proto_funcs[] = {
    JS_CGETSET_DEF("target", js_keyframe_effect_get_target, NULL),
    JS_CGETSET_DEF("duration", js_keyframe_effect_get_duration, NULL),
};
const size_t js_keyframe_effect_proto_funcs_count = sizeof(js_keyframe_effect_proto_funcs) / sizeof(js_keyframe_effect_proto_funcs[0]);

// Element.prototype.animate(keyframes, options)
GCValue js_element_animate(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    // Create KeyframeEffect
    GCValue effect_args[3] = { [0 ... (3) - 1] = GC_UNDEFINED_INIT };
    effect_args[0] = this_val;  // target
    effect_args[1] = argc > 0 ? argv[0] : JS_NULL;  // keyframes
    effect_args[2] = argc > 1 ? argv[1] : JS_NULL;  // options
    
    GCValue effect = js_keyframe_effect_constructor(ctx, JS_UNDEFINED, 3, effect_args);



    if (JS_IsException(effect)) {
        return effect;
    }
    
    // Create Animation with the effect
    GCValue anim_args[1] = { [0 ... (1) - 1] = GC_UNDEFINED_INIT };
    anim_args[0] = effect;
    GCValue animation = js_animation_constructor(ctx, JS_UNDEFINED, 1, anim_args);

    if (JS_IsException(animation)) {
        return animation;
    }
    
    // Auto-play the animation
    AnimationDataHandle anim = JS_GetOpaqueHandle(animation, js_animation_class_id);
    if (!SAFE_IS_NULL(anim)) {
        SAFE_SET(anim, AnimationDataHandle, play_state, 1);
    }
    
    // Set oncancel to null (not undefined) so Web Animations polyfill
    // feature detection skips its wrapping code path
    JS_SetPropertyStr(ctx, animation, "oncancel", JS_NULL);
    
    return animation;
}

// ============================================================================
// Font Loading API Implementation
// ============================================================================

// FontFaceData and FontFaceSetData structs are defined in browser_api_impl_types.h

void js_font_face_finalizer(JSRuntimeHandle rt, GCValue val) {
    // FontFaceData memory is managed by GC, no manual cleanup needed
    (void)rt;
    (void)val;
}

void js_font_face_set_finalizer(JSRuntimeHandle rt, GCValue val) {
    // FontFaceSetData memory is managed by GC, no manual cleanup needed
    (void)rt;
    (void)val;
}

void js_font_face_set_mark(JSRuntimeHandle rt, GCValue val, JS_MarkFunc *mark_func) {
    GCHandle ffs_handle = JS_GetOpaqueHandle(val, js_font_face_set_class_id);
    if (ffs_handle == GC_HANDLE_NULL) return;
    mark_func(rt, ffs_handle);
    FontFaceSetData *ffs = (FontFaceSetData *)gc_deref(ffs_handle);
    if (!ffs) return;
    JS_MarkValue(rt, ffs->loaded_fonts, mark_func);
}

JSClassDef js_font_face_class_def = {
    .class_name = "FontFace",
    .finalizer = js_font_face_finalizer,
};

JSClassDef js_font_face_set_class_def = {
    .class_name = "FontFaceSet",
    .finalizer = js_font_face_set_finalizer,
    .gc_mark   = js_font_face_set_mark,
};

// FontFace constructor
GCValue js_font_face_constructor(JSContextHandle ctx, GCValue new_target, int argc, GCValue *argv) {
    FontFaceDataHandle ff = font_face_create();
    if (SAFE_IS_NULL(ff)) return JS_ThrowTypeError(ctx, "Invalid FontFace");
    
    if (argc > 0) {
        const char *family = JS_ToCString(ctx, argv[0]);
        if (family) {
            SAFE_SET_STR(ff, FontFaceDataHandle, family, family);
        }
    }
    
    if (argc > 1) {
        const char *source = JS_ToCString(ctx, argv[1]);
        if (source) {
            SAFE_SET_STR(ff, FontFaceDataHandle, source, source);
        }
    }
    
    if (argc > 2 && JS_IsObject(argv[2])) {
        GCValue display_val = JS_GetPropertyStr(ctx, argv[2], "display");
        const char *display = JS_ToCString(ctx, display_val);
        if (display) {
            SAFE_SET_STR(ff, FontFaceDataHandle, display, display);
        }

    }
    
    GCValue obj = JS_NewObjectClass(ctx, js_font_face_class_id);
    JS_SetOpaqueHandle(obj, ff);
    return obj;
}

// FontFace.load()
GCValue js_font_face_load(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    // Return a resolved promise with this FontFace
    GCValue result = js_create_resolved_promise(ctx, this_val);

    return result;
}

// FontFace.loaded getter - returns a Promise that resolves to this FontFace
GCValue js_font_face_get_loaded(JSContextHandle ctx, GCValue this_val) {
    FontFaceDataHandle ff = JS_GetOpaqueHandle2(ctx, this_val, js_font_face_class_id);
    if (SAFE_IS_NULL(ff)) return JS_ThrowTypeError(ctx, "Invalid FontFace");
    // Return a resolved promise with this FontFace
    GCValue result = js_create_resolved_promise(ctx, this_val);

    return result;
}

// FontFace.family getter
GCValue js_font_face_get_family(JSContextHandle ctx, GCValue this_val) {
    FontFaceDataHandle ff = JS_GetOpaqueHandle2(ctx, this_val, js_font_face_class_id);
    if (SAFE_IS_NULL(ff)) return JS_ThrowTypeError(ctx, "Invalid FontFace");
    return JS_NewString(ctx, SAFE_GET_OR(ff, FontFaceDataHandle, family, ""));
}

// FontFace.status getter
GCValue js_font_face_get_status(JSContextHandle ctx, GCValue this_val) {
    return JS_NewString(ctx, "loaded");
}

const JSCFunctionListEntry js_font_face_proto_funcs[] = {
    JS_CFUNC_DEF("load", 0, js_font_face_load),
    JS_CGETSET_DEF("family", js_font_face_get_family, NULL),
    JS_CGETSET_DEF("status", js_font_face_get_status, NULL),
    JS_CGETSET_DEF("loaded", js_font_face_get_loaded, NULL),  // Now returns a proper Promise
};
const size_t js_font_face_proto_funcs_count = sizeof(js_font_face_proto_funcs) / sizeof(js_font_face_proto_funcs[0]);

// FontFaceSet.load(fontSpec)
/* (platform_api.js: the error for a font list that can't be parsed, or null) */
static GCValue font_spec_error(JSContextHandle ctx, int argc, GCValue *argv) {
    GCValue fn = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyberFontSpecError");
    if (!JS_IsFunction(ctx, fn) || argc < 1) return JS_NULL;
    GCValue e = JS_Call(ctx, fn, JS_UNDEFINED, 1, argv);
    if (JS_IsException(e)) { JS_GetException(ctx); return JS_NULL; }
    return e;
}

GCValue js_font_face_set_load(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    GCValue bad = font_spec_error(ctx, argc, argv);
    if (JS_IsObject(bad)) {
        GCValue funcs[2] = { GC_UNDEFINED_INIT, GC_UNDEFINED_INIT };
        GCValue p = JS_NewPromiseCapability(ctx, funcs);
        JS_Call(ctx, funcs[1], JS_UNDEFINED, 1, &bad);
        return p;
    }
    // Return a resolved promise with empty array (all fonts "loaded")
    GCValue empty_array = JS_NewArray(ctx);
    GCValue result = js_create_resolved_promise(ctx, empty_array);

    return result;
}

// FontFaceSet.check(fontSpec)
GCValue js_font_face_set_check(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    GCValue bad = font_spec_error(ctx, argc, argv);
    if (JS_IsObject(bad)) return JS_Throw(ctx, bad);
    // Always return true (fonts are available)
    return JS_TRUE;
}

/* (web faces still to load) */
/* __cyberDocResponse(): [responseStart, responseEnd] of the page document, ms since the epoch (0: not known) */
GCValue js_doc_response(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    extern void page_doc_response_times(double *start, double *end);
    (void)this_val; (void)argc; (void)argv;
    double a = 0, b = 0;
    page_doc_response_times(&a, &b);
    GCValue r = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, r, 0, JS_NewFloat64(ctx, a));
    JS_SetPropertyUint32(ctx, r, 1, JS_NewFloat64(ctx, b));
    return r;
}
static GCValue js_fonts_queued(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    extern int font_registry_queued_count(void);
    (void)this_val; (void)argc; (void)argv;
    return JS_NewInt32(ctx, font_registry_queued_count());
}

// FontFaceSet.ready getter: settled once no web face asked for is still loading (at most 3 s)
GCValue js_font_face_set_get_ready(JSContextHandle ctx, GCValue this_val) {
    extern int font_registry_queued_count(void);
    if (getenv("CYBER_FONT_LOG")) fprintf(stderr, "[fonts] ready asked at %lu: %d queued\n", (unsigned long)GetTickCount(), font_registry_queued_count());
    GCValue global = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, global, "__cyberFontsQueued", JS_NewCFunction(ctx, js_fonts_queued, "__cyberFontsQueued", 0));
    /* (style and layout up to date first -- a <style> just inserted has its @font-face faces, and the loads its text
     * asks for, queued -- but in a timer turn, not inside the read: Google Docs reads ready in the middle of its
     * DOM work, each read a whole forced layout, ~50 ms of its load.  CYBER_FONTS_READY_SYNC=1: inside the read) */
    static int sync_ = -1;
    if (sync_ < 0) { const char *e_ = getenv("CYBER_FONTS_READY_SYNC"); sync_ = e_ && e_[0] == '1'; }
    if (sync_) {
        static const char flush[] = "void (globalThis.document && document.documentElement && document.documentElement.offsetWidth)";
        GCValue fr = JS_Eval(ctx, flush, sizeof flush - 1, "<fonts.ready flush>", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(fr)) JS_GetException(ctx);
        if (font_registry_queued_count() <= 0) return js_create_empty_resolved_promise(ctx);
    }
    static const char src[] = "new Promise(function (r) { var t0 = Date.now(); (function p(first) { "
                              "if (first) void (globalThis.document && document.documentElement && document.documentElement.offsetWidth); "
                              "if (!globalThis.__cyberFontsQueued() || Date.now() - t0 > 3000) r(); else setTimeout(p, 16); })(false); })";
    static const char src_late[] = "new Promise(function (r) { var t0 = Date.now(); function p(first) { "
                              "if (first) void (globalThis.document && document.documentElement && document.documentElement.offsetWidth); "
                              "if (!globalThis.__cyberFontsQueued() || Date.now() - t0 > 3000) r(); else setTimeout(p, 16); } setTimeout(function () { p(true); }, FIRST_DELAY); })";
    /* (its first look, the layout it forces, 1 ms out: a timer the parser holds (timer_api.c), so a read from a
     * document still being parsed lays out the parsed document, once -- Google Docs reads ready from its first
     * scripts, and the forced layout of the half-built page was ~40 ms of its parse.  CYBER_FONTS_READY_DELAY=<ms>) */
    static char late_[sizeof src_late + 16];
    if (!late_[0]) {
        const char *e_ = getenv("CYBER_FONTS_READY_DELAY");
        int d_ = e_ ? atoi(e_) : 1;
        const char *at_ = strstr(src_late, "FIRST_DELAY");
        snprintf(late_, sizeof late_, "%.*s%d%s", (int)(at_ - src_late), src_late, d_ < 0 ? 0 : d_, at_ + 11);
    }
    GCValue p = sync_ ? JS_Eval(ctx, src, sizeof src - 1, "<fonts.ready>", JS_EVAL_TYPE_GLOBAL)
                      : JS_Eval(ctx, late_, strlen(late_), "<fonts.ready>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(p)) { JS_GetException(ctx); return js_create_empty_resolved_promise(ctx); }
    return p;
}

// FontFaceSet.status getter
GCValue js_font_face_set_get_status(JSContextHandle ctx, GCValue this_val) {
    extern int font_registry_queued_count(void);
    (void)this_val;
    return JS_NewString(ctx, font_registry_queued_count() > 0 ? "loading" : "loaded");   /* (a web face asked for still loading) */
}

// FontFaceSet.add(fontFace)
GCValue js_font_face_set_add(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    return JS_UNDEFINED;
}

// FontFaceSet.delete(fontFace)
GCValue js_font_face_set_delete(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    return JS_TRUE;
}

// FontFaceSet.clear()
GCValue js_font_face_set_clear(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    return JS_UNDEFINED;
}

// FontFaceSet.has(fontFace)
GCValue js_font_face_set_has(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    return JS_TRUE;
}

// FontFaceSet.forEach(callback)
GCValue js_font_face_set_forEach(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    return JS_UNDEFINED;
}

// FontFaceSet[Symbol.iterator]()
GCValue js_font_face_set_iterator(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue array_ctor = JS_GetPropertyStr(ctx, global, "Array");
    GCValue empty_array = JS_CallConstructor(ctx, array_ctor, 0, NULL);
    GCValue result = JS_GetPropertyStr(ctx, empty_array, "values");
    GCValue iterator = JS_Call(ctx, result, empty_array, 0, NULL);




    return iterator;
}

const JSCFunctionListEntry js_font_face_set_proto_funcs[] = {
    JS_CFUNC_DEF("load", 1, js_font_face_set_load),
    JS_CFUNC_DEF("check", 1, js_font_face_set_check),
    JS_CGETSET_DEF("ready", js_font_face_set_get_ready, NULL),
    JS_CGETSET_DEF("status", js_font_face_set_get_status, NULL),
    JS_CFUNC_DEF("add", 1, js_font_face_set_add),
    JS_CFUNC_DEF("delete", 1, js_font_face_set_delete),
    JS_CFUNC_DEF("clear", 0, js_font_face_set_clear),
    JS_CFUNC_DEF("has", 1, js_font_face_set_has),
    JS_CFUNC_DEF("forEach", 1, js_font_face_set_forEach),
    JS_CFUNC_DEF("values", 0, js_font_face_set_iterator),
    JS_CFUNC_DEF("keys", 0, js_font_face_set_iterator),
    JS_CFUNC_DEF("entries", 0, js_font_face_set_iterator),
    JS_CFUNC_DEF("[Symbol.iterator]", 0, js_font_face_set_iterator),
};
const size_t js_font_face_set_proto_funcs_count = sizeof(js_font_face_set_proto_funcs) / sizeof(js_font_face_set_proto_funcs[0]);

// ============================================================================
// MutationObserver Implementation
// ============================================================================

// MutationObserverData struct is defined in browser_api_impl_types.h

void js_mutation_observer_finalizer(JSRuntimeHandle rt, GCValue val) {
    // MutationObserverData memory is managed by GC, no manual cleanup needed
    (void)rt;
    (void)val;
}

void js_mutation_observer_mark(JSRuntimeHandle rt, GCValue val, JS_MarkFunc *mark_func) {
    GCHandle mo_handle = JS_GetOpaqueHandle(val, js_mutation_observer_class_id);
    if (mo_handle == GC_HANDLE_NULL) return;
    mark_func(rt, mo_handle);
    MutationObserverData *mo = (MutationObserverData *)gc_deref(mo_handle);
    if (!mo) return;
    JS_MarkValue(rt, mo->callback, mark_func);
}

JSClassDef js_mutation_observer_class_def = {
    .class_name = "MutationObserver",
    .finalizer = js_mutation_observer_finalizer,
    .gc_mark   = js_mutation_observer_mark,
};

/* (a registration list or the registry changed: g_mo_ver moves, the caches below are rebuilt when next asked) */
static uint32_t g_mo_ver = 1;
static void mo_dirty(void) { g_mo_ver++; }

// Forward declarations for the async-delivery helpers defined below.
static void mo_registry_add(JSContextHandle ctx, GCValue observer);
static void mo_registry_remove(JSContextHandle ctx, GCValue observer);
static void mo_schedule_callback(JSContextHandle ctx, GCValue observer);
static void mo_drop_transients(JSContextHandle ctx, GCValue observer, GCValue source);

// MutationObserver constructor
GCValue js_mutation_observer_constructor(JSContextHandle ctx, GCValue new_target, int argc, GCValue *argv) {
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
        return JS_ThrowTypeError(ctx, "MutationObserver constructor requires a callback function");
    }
    
    MutationObserverDataHandle mo = mutation_observer_create(ctx, argv[0]);
    if (SAFE_IS_NULL(mo)) return JS_ThrowTypeError(ctx, "Invalid MutationObserver");
    
    GCValue obj = JS_NewObjectClass(ctx, js_mutation_observer_class_id);
    JS_SetOpaqueHandle(obj, mo);
    
    static uint32_t created;
    JS_SetPropertyStr(ctx, obj, "__mo_seq", JS_NewUint32(ctx, ++created));
    JS_SetPropertyStr(ctx, obj, "__mo_callback", argv[0]);
    JS_SetPropertyStr(ctx, obj, "__mo_records", JS_NewArray(ctx));
    JS_SetPropertyStr(ctx, obj, "__mo_scheduled", JS_FALSE);
    JS_SetPropertyStr(ctx, obj, "__mo_target", JS_UNDEFINED);
    JS_SetPropertyStr(ctx, obj, "__mo_options", JS_UNDEFINED);
    JS_SetPropertyStr(ctx, obj, "__mo_subtree", JS_FALSE);
    JS_SetPropertyStr(ctx, obj, "__mo_regs", JS_NewArray(ctx));
    JS_SetPropertyStr(ctx, obj, "__mo_registered", JS_FALSE);
    mo_dirty();
    return obj;
}

// MutationObserver.prototype.observe(target, options)
GCValue js_mutation_observer_observe(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (argc < 1) return JS_ThrowTypeError(ctx, "observe requires a target node");
    GCValue target = argv[0];
    if (JS_IsNull(target) || JS_IsUndefined(target) || !JS_IsObject(target)) {
        return JS_ThrowTypeError(ctx, "observe target must be a Node");
    }

    /* (MutationObserverInit: attributes and characterData are implied by
     * their old-value and filter members when not given) */
    GCValue o = argc >= 2 && JS_IsObject(argv[1]) ? argv[1] : JS_UNDEFINED;
    GCValue v_attrs = JS_IsObject(o) ? JS_GetPropertyStr(ctx, o, "attributes") : JS_UNDEFINED;
    GCValue v_cdata = JS_IsObject(o) ? JS_GetPropertyStr(ctx, o, "characterData") : JS_UNDEFINED;
    GCValue v_aov = JS_IsObject(o) ? JS_GetPropertyStr(ctx, o, "attributeOldValue") : JS_UNDEFINED;
    GCValue v_cov = JS_IsObject(o) ? JS_GetPropertyStr(ctx, o, "characterDataOldValue") : JS_UNDEFINED;
    GCValue v_filter = JS_IsObject(o) ? JS_GetPropertyStr(ctx, o, "attributeFilter") : JS_UNDEFINED;
    bool child_list = JS_IsObject(o) && JS_ToBool(ctx, JS_GetPropertyStr(ctx, o, "childList"));
    bool subtree = JS_IsObject(o) && JS_ToBool(ctx, JS_GetPropertyStr(ctx, o, "subtree"));
    bool attributes = JS_ToBool(ctx, v_attrs), character_data = JS_ToBool(ctx, v_cdata);
    bool attr_old = JS_ToBool(ctx, v_aov), cdata_old = JS_ToBool(ctx, v_cov);
    bool has_filter = !JS_IsUndefined(v_filter);
    if (JS_IsUndefined(v_attrs) && (!JS_IsUndefined(v_aov) || has_filter)) attributes = true;
    if (JS_IsUndefined(v_cdata) && !JS_IsUndefined(v_cov)) character_data = true;
    if (!child_list && !attributes && !character_data)
        return JS_ThrowTypeError(ctx, "Failed to execute 'observe' on 'MutationObserver': The options object must set at "
                                      "least one of 'attributes', 'characterData', or 'childList' to true.");
    if ((attr_old || has_filter) && !attributes)
        return JS_ThrowTypeError(ctx, "Failed to execute 'observe' on 'MutationObserver': 'attributeOldValue' or "
                                      "'attributeFilter' is present while 'attributes' is false.");
    if (cdata_old && !character_data)
        return JS_ThrowTypeError(ctx, "Failed to execute 'observe' on 'MutationObserver': 'characterDataOldValue' is "
                                      "true while 'characterData' is false.");

    GCValue options = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, options, "childList", JS_NewBool(ctx, child_list));
    JS_SetPropertyStr(ctx, options, "subtree", JS_NewBool(ctx, subtree));
    JS_SetPropertyStr(ctx, options, "characterData", JS_NewBool(ctx, character_data));
    JS_SetPropertyStr(ctx, options, "attributes", JS_NewBool(ctx, attributes));
    JS_SetPropertyStr(ctx, options, "attributeOldValue", JS_NewBool(ctx, attr_old));
    JS_SetPropertyStr(ctx, options, "characterDataOldValue", JS_NewBool(ctx, cdata_old));
    if (has_filter) {
        /* (sequence<DOMString>) */
        GCValue list = JS_NewArray(ctx);
        uint32_t n = 0;
        JS_ToUint32(ctx, &n, JS_GetPropertyStr(ctx, v_filter, "length"));
        for (uint32_t i = 0; i < n; i++) {
            GCValue s = JS_ToString(ctx, JS_GetPropertyUint32(ctx, v_filter, i));
            if (JS_IsException(s)) return s;
            JS_SetPropertyUint32(ctx, list, i, s);
        }
        JS_SetPropertyStr(ctx, options, "attributeFilter", list);
    }

    /* One registration per target (observing the same node again replaces
     * its options); the observer joins the delivery registry on its first
     * observe after construction or disconnect. */
    GCValue regs = JS_GetPropertyStr(ctx, this_val, "__mo_regs");
    if (!JS_IsArray(ctx, regs)) {
        regs = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, this_val, "__mo_regs", regs);
    }
    {
        GCValue rlen_val = JS_GetPropertyStr(ctx, regs, "length");
        uint32_t rlen = 0, ri;
        JS_ToUint32(ctx, &rlen, rlen_val);
        for (ri = 0; ri < rlen; ri++) {
            GCValue r = JS_GetPropertyUint32(ctx, regs, ri);
            if (JS_StrictEq(ctx, JS_GetPropertyStr(ctx, r, "target"), target) &&
                !JS_ToBool(ctx, JS_GetPropertyStr(ctx, r, "transient"))) {
                mo_drop_transients(ctx, this_val, r);
                JS_ToUint32(ctx, &rlen, JS_GetPropertyStr(ctx, regs, "length"));
                for (ri = 0; ri < rlen; ri++)
                    if (JS_StrictEq(ctx, JS_GetPropertyUint32(ctx, regs, ri), r)) break;
                break;
            }
        }
        GCValue reg = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, reg, "target", target);
        JS_SetPropertyStr(ctx, reg, "options", options);
        JS_SetPropertyUint32(ctx, regs, ri, reg);
        mo_dirty();
    }
    if (!JS_ToBool(ctx, JS_GetPropertyStr(ctx, this_val, "__mo_registered"))) {
        mo_registry_add(ctx, this_val);
        JS_SetPropertyStr(ctx, this_val, "__mo_registered", JS_TRUE);
    }

    JS_SetPropertyStr(ctx, this_val, "__mo_target", target);
    JS_SetPropertyStr(ctx, this_val, "__mo_options", options);
    JS_SetPropertyStr(ctx, this_val, "__mo_childList", JS_NewBool(ctx, child_list));
    JS_SetPropertyStr(ctx, this_val, "__mo_subtree", JS_NewBool(ctx, subtree));

    return JS_UNDEFINED;
}

// MutationObserver.prototype.disconnect()
GCValue js_mutation_observer_disconnect(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    mo_registry_remove(ctx, this_val);
    JS_SetPropertyStr(ctx, this_val, "__mo_registered", JS_FALSE);
    JS_SetPropertyStr(ctx, this_val, "__mo_regs", JS_NewArray(ctx));
    mo_dirty();
    JS_SetPropertyStr(ctx, this_val, "__mo_records", JS_NewArray(ctx));   /* queue emptied */
    JS_SetPropertyStr(ctx, this_val, "__mo_target", JS_UNDEFINED);
    JS_SetPropertyStr(ctx, this_val, "__mo_options", JS_UNDEFINED);
    JS_SetPropertyStr(ctx, this_val, "__mo_childList", JS_FALSE);
    JS_SetPropertyStr(ctx, this_val, "__mo_subtree", JS_FALSE);
    return JS_UNDEFINED;
}

// MutationObserver.prototype.takeRecords()
GCValue js_mutation_observer_takeRecords(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    /* The queued records, emptying the queue (the pending delivery then
     * finds nothing and skips the callback). */
    GCValue records = JS_GetPropertyStr(ctx, this_val, "__mo_records");
    JS_SetPropertyStr(ctx, this_val, "__mo_records", JS_NewArray(ctx));
    return JS_IsArray(ctx, records) ? records : JS_NewArray(ctx);
}

// ============================================================================
// Async MutationObserver delivery
// ============================================================================

static GCValue mo_registry(JSContextHandle ctx) {
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue reg = JS_GetPropertyStr(ctx, global, "__cyber_mo_registry");
    if (!JS_IsArray(ctx, reg)) {
        reg = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, global, "__cyber_mo_registry", reg);
    }
    return reg;
}

static void mo_registry_add(JSContextHandle ctx, GCValue observer) {
    mo_dirty();
    GCValue reg = mo_registry(ctx);
    GCValue len_val = JS_GetPropertyStr(ctx, reg, "length");
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, len_val);
    JS_SetPropertyUint32(ctx, reg, len, observer);
}

static void mo_registry_remove(JSContextHandle ctx, GCValue observer) {
    mo_dirty();
    GCValue reg = mo_registry(ctx);
    GCValue len_val = JS_GetPropertyStr(ctx, reg, "length");
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, len_val);
    for (uint32_t i = 0; i < len; i++) {
        GCValue item = JS_GetPropertyUint32(ctx, reg, i);
        if (JS_StrictEq(ctx, item, observer)) {
            for (uint32_t j = i; j + 1 < len; j++) {
                GCValue next = JS_GetPropertyUint32(ctx, reg, j + 1);
                JS_SetPropertyUint32(ctx, reg, j, next);
            }
            JS_SetPropertyStr(ctx, reg, "length", JS_NewInt32(ctx, (int32_t)(len - 1)));
            return;
        }
    }
}

static bool mo_node_contains(JSContextHandle ctx, GCValue ancestor, GCValue descendant) {
    /* (two nodes: up the store's parents, as parentNode reads them, not a getter call a step: github.com's
     * hydration removed hundreds of nodes under subtree observers, each walking every registration's) */
    NodeId a = dom_node_of(ancestor), d = dom_node_of(descendant);
    if (a && d) {
        for (NodeId c = d; c; c = dom_parent(c))
            if (c == a) return true;
        return false;
    }
    GCValue cur = descendant;
    while (!JS_IsUndefined(cur) && !JS_IsNull(cur) && JS_IsObject(cur)) {
        if (JS_StrictEq(ctx, cur, ancestor)) return true;
        cur = JS_GetPropertyStr(ctx, cur, "parentNode");
    }
    return false;
}

static bool mo_registration_interested(JSContextHandle ctx, GCValue ot, GCValue opts, GCValue target,
                                       const char *type);

/* The options of the observer's registration interested in a change of
 * this type at target (undefined: none). */
static GCValue mo_interested_options(JSContextHandle ctx, GCValue observer, GCValue target, const char *type) {
    GCValue regs = JS_GetPropertyStr(ctx, observer, "__mo_regs");
    if (!JS_IsArray(ctx, regs)) return JS_UNDEFINED;
    GCValue len_val = JS_GetPropertyStr(ctx, regs, "length");
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, len_val);
    for (uint32_t i = 0; i < len; i++) {
        GCValue r = JS_GetPropertyUint32(ctx, regs, i);
        GCValue opts = JS_GetPropertyStr(ctx, r, "options");
        if (mo_registration_interested(ctx, JS_GetPropertyStr(ctx, r, "target"), opts, target, type)) return opts;
    }
    return JS_UNDEFINED;
}

static bool mo_observer_interested(JSContextHandle ctx, GCValue observer, GCValue target, const char *type) {
    return !JS_IsUndefined(mo_interested_options(ctx, observer, target, type));
}

static bool mo_filter_allows(JSContextHandle ctx, GCValue opts, const char *name);

/* Does any of the observer's registrations take this change (DOM "queue a
 * mutation record" step 4: attributes through its filter)?  *want_old: does
 * any that takes it ask for the old value (old_flag, its option)? */
static bool mo_match(JSContextHandle ctx, GCValue observer, GCValue target, const char *type, const char *name,
                     bool ns_attr, const char *old_flag, bool *want_old) {
    *want_old = false;
    GCValue regs = JS_GetPropertyStr(ctx, observer, "__mo_regs");
    if (!JS_IsArray(ctx, regs)) return false;
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, JS_GetPropertyStr(ctx, regs, "length"));
    bool any = false;
    for (uint32_t i = 0; i < len; i++) {
        GCValue r = JS_GetPropertyUint32(ctx, regs, i);
        GCValue opts = JS_GetPropertyStr(ctx, r, "options");
        if (!mo_registration_interested(ctx, JS_GetPropertyStr(ctx, r, "target"), opts, target, type)) continue;
        /* (an attribute in a namespace never passes an attributeFilter) */
        if (ns_attr && JS_IsArray(ctx, JS_GetPropertyStr(ctx, opts, "attributeFilter"))) continue;
        if (name && !mo_filter_allows(ctx, opts, name)) continue;
        any = true;
        if (JS_ToBool(ctx, JS_GetPropertyStr(ctx, opts, old_flag))) *want_old = true;
    }
    return any;
}

/* Does a registration's attributeFilter (if any) let the name through? */
static bool mo_filter_allows(JSContextHandle ctx, GCValue opts, const char *name) {
    GCValue filter = JS_GetPropertyStr(ctx, opts, "attributeFilter");
    if (!JS_IsArray(ctx, filter)) return true;
    uint32_t n = 0;
    JS_ToUint32(ctx, &n, JS_GetPropertyStr(ctx, filter, "length"));
    for (uint32_t i = 0; i < n; i++) {
        const char *s = JS_ToCString(ctx, JS_GetPropertyUint32(ctx, filter, i));
        if (s && name && !strcmp(s, name)) return true;
    }
    return false;
}

static bool mo_registration_interested(JSContextHandle ctx, GCValue ot, GCValue opts, GCValue target,
                                       const char *type) {
    if (JS_IsUndefined(ot) || JS_IsNull(ot)) return false;
    if (!JS_IsObject(opts)) return false;

    bool wants = false;
    if (strcmp(type, "childList") == 0) {
        GCValue v = JS_GetPropertyStr(ctx, opts, "childList");
        wants = JS_ToBool(ctx, v);
    } else if (strcmp(type, "characterData") == 0) {
        GCValue v = JS_GetPropertyStr(ctx, opts, "characterData");
        wants = JS_ToBool(ctx, v);
    } else if (strcmp(type, "attributes") == 0) {
        GCValue v = JS_GetPropertyStr(ctx, opts, "attributes");
        wants = JS_ToBool(ctx, v);
    }
    if (!wants) return false;

    if (JS_StrictEq(ctx, ot, target)) return true;
    GCValue subtree_val = JS_GetPropertyStr(ctx, opts, "subtree");
    if (JS_ToBool(ctx, subtree_val)) {
        return mo_node_contains(ctx, ot, target);
    }
    return false;
}

/* What each observer of the registry observes, natively: its registrations' target nodes and what they
 * take, rebuilt when g_mo_ver moved.  Every DOM change asked each observer's registrations through their
 * JS objects, by property name: Gemini's chat turns, built node by node under its observers, spent ~40%
 * of their appendChild and setAttribute time there.  The cache says only which observers can't take a
 * change; those that may are asked as before.  CYBER_MO_CACHE=0: none. */
enum { MOC_CHILD = 1, MOC_ATTR = 2, MOC_CDATA = 4, MOC_SUBTREE = 8, MOC_ANY = 16, MOC_AOV = 32, MOC_COV = 64, MOC_FILTER = 128 };
/* (a registration: its target node, what it takes; fi, fn: its attributeFilter's names, fnames[fi .. fi + fn),
 * with MOC_FILTER; obs: its observer's index in the registry, jsi: its index in that observer's __mo_regs;
 * next: the next one of its node's hash chain) */
typedef struct { NodeId node; unsigned char flags; int fi, fn; int obs, jsi; int next; } MoCacheReg;
typedef struct {
    JSContextHandle ctx;
    uint32_t ver;
    int nobs;
    int *first;           /* (nobs + 1: observer i's registrations as built are regs[first[i] .. first[i+1])) */
    MoCacheReg *regs;
    int nregs, cap, obs_cap, built;   /* (built: those of the build; after them transient ones added since) */
    char **fnames;
    int nf, fcap;
    int *head;            /* (hcap chains by node) */
    int hcap;
    unsigned char *oany;  /* (an observer with a registration not known natively: asked through JS) */
    signed char *verdict; /* (of the last mo_cache_eval: 1 takes it, 0 not, -1 not known) */
    unsigned char *wold;  /* (and whether a taker asks the old value) */
} MoCache;
static MoCache g_moc[4];
static int g_moc_next;
static int mo_cache_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = cyber_getenv("CYBER_MO_CACHE"); on = !(e && e[0] == '0'); }
    return on;
}
static inline uint32_t mo_node_hash(NodeId n, int cap) { return ((uint32_t)n * 2654435761u) >> 7 & (uint32_t)(cap - 1); }
static bool mo_cache_rehash(MoCache *c, int want) {
    int nc = c->hcap ? c->hcap : 64;
    while (nc < want * 2) nc *= 2;
    if (nc != c->hcap) {
        int *nh = (int *)realloc(c->head, (size_t)nc * sizeof(int));
        if (!nh) return false;
        c->head = nh;
        c->hcap = nc;
    }
    for (int i = 0; i < c->hcap; i++) c->head[i] = -1;
    for (int i = 0; i < c->nregs; i++) {
        MoCacheReg *r = &c->regs[i];
        if (r->flags & MOC_ANY) continue;
        uint32_t h = mo_node_hash(r->node, c->hcap);
        r->next = c->head[h];
        c->head[h] = i;
    }
    return true;
}
static MoCacheReg *mo_cache_push(MoCache *c) {
    if (c->nregs == c->cap) {
        int nc = c->cap ? c->cap * 2 : 64;
        MoCacheReg *nv = (MoCacheReg *)realloc(c->regs, (size_t)nc * sizeof(MoCacheReg));
        if (!nv) return NULL;
        c->regs = nv;
        c->cap = nc;
    }
    MoCacheReg *r = &c->regs[c->nregs++];
    memset(r, 0, sizeof *r);
    r->next = -1;
    return r;
}
static MoCache *mo_cache(JSContextHandle ctx, GCValue registry, uint32_t nobs) {
    if (!mo_cache_on()) return NULL;
    MoCache *c = NULL;
    for (int i = 0; i < 4; i++) if (g_moc[i].ctx == ctx) { c = &g_moc[i]; break; }
    if (c && c->ver == g_mo_ver && c->nobs == (int)nobs) return c;
    if (!c) { c = &g_moc[g_moc_next]; g_moc_next = (g_moc_next + 1) & 3; c->ctx = ctx; }
    c->ver = 0;
    if ((int)nobs + 1 > c->obs_cap) {
        int nc = (int)nobs + 16;
        int *nf = (int *)realloc(c->first, (size_t)nc * sizeof(int));
        if (!nf) return NULL;
        c->first = nf;
        unsigned char *na = (unsigned char *)realloc(c->oany, (size_t)nc);
        if (!na) return NULL;
        c->oany = na;
        signed char *nv = (signed char *)realloc(c->verdict, (size_t)nc);
        if (!nv) return NULL;
        c->verdict = nv;
        unsigned char *nw = (unsigned char *)realloc(c->wold, (size_t)nc);
        if (!nw) return NULL;
        c->wold = nw;
        c->obs_cap = nc;
    }
    c->nregs = 0;
    for (int i = 0; i < c->nf; i++) free(c->fnames[i]);
    c->nf = 0;
    for (uint32_t o = 0; o < nobs; o++) {
        c->first[o] = c->nregs;
        c->oany[o] = 0;
        GCValue obs = JS_GetPropertyUint32(ctx, registry, o);
        GCValue regs = JS_GetPropertyStr(ctx, obs, "__mo_regs");
        uint32_t n = 0;
        if (JS_IsArray(ctx, regs)) JS_ToUint32(ctx, &n, JS_GetPropertyStr(ctx, regs, "length"));
        for (uint32_t i = 0; i < n; i++) {
            GCValue r = JS_GetPropertyUint32(ctx, regs, i);
            GCValue opts = JS_GetPropertyStr(ctx, r, "options");
            GCValue t = JS_GetPropertyStr(ctx, r, "target");
            if (JS_IsUndefined(t) || JS_IsNull(t) || !JS_IsObject(opts)) continue;   /* (takes nothing) */
            unsigned char fl = 0;
            if (JS_ToBool(ctx, JS_GetPropertyStr(ctx, opts, "childList"))) fl |= MOC_CHILD;
            if (JS_ToBool(ctx, JS_GetPropertyStr(ctx, opts, "attributes"))) fl |= MOC_ATTR;
            if (JS_ToBool(ctx, JS_GetPropertyStr(ctx, opts, "characterData"))) fl |= MOC_CDATA;
            if (JS_ToBool(ctx, JS_GetPropertyStr(ctx, opts, "subtree"))) fl |= MOC_SUBTREE;
            if (JS_ToBool(ctx, JS_GetPropertyStr(ctx, opts, "attributeOldValue"))) fl |= MOC_AOV;
            if (JS_ToBool(ctx, JS_GetPropertyStr(ctx, opts, "characterDataOldValue"))) fl |= MOC_COV;
            NodeId nd = dom_node_of(t);
            if (!nd) fl |= MOC_ANY;
            int fi = c->nf, fnn = 0;
            GCValue filter = JS_GetPropertyStr(ctx, opts, "attributeFilter");
            if (JS_IsArray(ctx, filter)) {
                fl |= MOC_FILTER;
                uint32_t fl_n = 0;
                JS_ToUint32(ctx, &fl_n, JS_GetPropertyStr(ctx, filter, "length"));
                for (uint32_t k = 0; k < fl_n; k++) {
                    const char *s = JS_ToCString(ctx, JS_GetPropertyUint32(ctx, filter, k));
                    if (!s) continue;
                    if (c->nf == c->fcap) {
                        int nc = c->fcap ? c->fcap * 2 : 32;
                        char **nv = (char **)realloc(c->fnames, (size_t)nc * sizeof(char *));
                        if (!nv) { fl |= MOC_ANY; break; }
                        c->fnames = nv;
                        c->fcap = nc;
                    }
                    char *d = strdup(s);
                    if (!d) { fl |= MOC_ANY; break; }
                    c->fnames[c->nf++] = d;
                    fnn++;
                }
            }
            MoCacheReg *cr = mo_cache_push(c);
            if (!cr) return NULL;
            cr->node = nd;
            cr->flags = fl;
            cr->fi = fi;
            cr->fn = fnn;
            cr->obs = (int)o;
            cr->jsi = (int)i;
            if (fl & MOC_ANY) c->oany[o] = 1;
        }
    }
    c->first[nobs] = c->nregs;
    c->built = c->nregs;
    c->nobs = (int)nobs;
    if (!mo_cache_rehash(c, c->nregs)) return NULL;
    c->ver = g_mo_ver;
    return c;
}

/* (the takers of a change of type want (MOC_*) at node t, for an attribute named name (in a namespace: ns_attr),
 * into c->verdict and c->wold by observer: one walk up t's parents, each a hash look-up of the registrations on
 * that node.  As mo_match over the registrations' JS objects, which every DOM change asked each observer's
 * registrations by property name, a walk up the parents each subtree one: Gemini's chat turns, built under ~30
 * observers, spent ~40% of their appendChild and setAttribute time there.  want 0: the registrations with
 * subtree at or above t, whatever they take (transient ones' sources).  False: not known (each -1).
 * CYBER_MO_TAKE=0: never known) */
static bool mo_cache_eval(MoCache *c, NodeId t, unsigned want, const char *name, bool ns_attr) {
    static int env = -1;
    if (env < 0) { const char *e = cyber_getenv("CYBER_MO_TAKE"); env = !(e && e[0] == '0'); }
    if (!c) return false;
    if (!env || !t || !c->hcap) { memset(c->verdict, -1, (size_t)c->nobs); return false; }
    for (int o = 0; o < c->nobs; o++) { c->verdict[o] = c->oany[o] ? -1 : 0; c->wold[o] = 0; }
    for (NodeId x = t; x; x = dom_parent(x)) {
        for (int i = c->head[mo_node_hash(x, c->hcap)]; i >= 0; i = c->regs[i].next) {
            const MoCacheReg *r = &c->regs[i];
            if (r->node != x || c->verdict[r->obs] < 0) continue;
            if (x != t && !(r->flags & MOC_SUBTREE)) continue;
            if (!want) {
                if (!(r->flags & MOC_SUBTREE)) continue;
            } else {
                if (!(r->flags & want)) continue;
                if (want == MOC_ATTR && (r->flags & MOC_FILTER)) {
                    if (ns_attr) continue;
                    if (name) {
                        int k = 0;
                        while (k < r->fn && strcmp(c->fnames[r->fi + k], name)) k++;
                        if (k == r->fn) continue;
                    }
                }
            }
            c->verdict[r->obs] = 1;
            if ((want == MOC_ATTR && (r->flags & MOC_AOV)) || (want == MOC_CDATA && (r->flags & MOC_COV))) c->wold[r->obs] = 1;
        }
    }
    return true;
}
/* (observer o's verdict of the last mo_cache_eval: 1, 0 or -1) */
static int mo_cache_verdict(const MoCache *c, int o, bool *want_old) {
    *want_old = false;
    if (!c || o < 0 || o >= c->nobs) return -1;
    if (c->verdict[o] == 1) *want_old = c->wold[o];
    return c->verdict[o];
}
/* (the native registration for observer o's __mo_regs[jsi], NULL not known) */
static const MoCacheReg *mo_cache_reg_of(const MoCache *c, int o, int jsi) {
    if (!c || o < 0 || o >= c->nobs) return NULL;
    for (int i = c->first[o]; i < c->first[o + 1]; i++) if (c->regs[i].jsi == jsi) return &c->regs[i];
    for (int i = c->built; i < c->nregs; i++) if (c->regs[i].obs == o && c->regs[i].jsi == jsi) return &c->regs[i];
    return NULL;
}
/* (a transient registration added to observer o's __mo_regs[jsi]: on node, as src takes) */
static bool mo_cache_add_transient(MoCache *c, int o, int jsi, NodeId node, const MoCacheReg *src) {
    if (!node || !src) return false;
    int si = (int)(src - c->regs);
    MoCacheReg *r = mo_cache_push(c);
    if (!r) return false;
    src = &c->regs[si];   /* (the push may have moved them) */
    r->node = node;
    r->flags = src->flags;
    r->fi = src->fi;
    r->fn = src->fn;
    r->obs = o;
    r->jsi = jsi;
    if (c->nregs * 2 > c->hcap) return mo_cache_rehash(c, c->nregs);
    uint32_t h = mo_node_hash(node, c->hcap);
    r->next = c->head[h];
    c->head[h] = c->nregs - 1;
    return true;
}

/* Is any MutationObserver observing anything?  (A cheap test before
 * building records for many changes at once, as the parser makes.) */
bool mo_any_observing(JSContextHandle ctx) {
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, JS_GetPropertyStr(ctx, mo_registry(ctx), "length"));
    return len > 0;
}

/* Would a childList change of `target` be observed?  (Mutations skip
 * building records, and wrappers for the changed nodes, when not.) */
bool mo_child_list_observed(JSContextHandle ctx, GCValue target) {
    GCValue reg = mo_registry(ctx);
    GCValue len_val = JS_GetPropertyStr(ctx, reg, "length");
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, len_val);
    MoCache *mc = len ? mo_cache(ctx, reg, len) : NULL;
    NodeId tn = mc ? dom_node_of(target) : 0;
    bool ev_ = mo_cache_eval(mc, tn, MOC_CHILD, NULL, false);
    for (uint32_t i = 0; i < len; i++) {
        bool wo_;
        int tk_ = ev_ ? mo_cache_verdict(mc, (int)i, &wo_) : -1;
        if (tk_ == 0) continue;
        if (tk_ == 1) return true;
        GCValue observer = JS_GetPropertyUint32(ctx, reg, i);
        if (mo_observer_interested(ctx, observer, target, "childList")) return true;
    }
    return false;
}

/* ---- MutationRecord: its attributes are its prototype's getters, over
 * the record's hidden fields (__mr_<name>) ---- */

static const char *const k_mr_fields[] = { "type", "target", "addedNodes", "removedNodes", "previousSibling",
                                           "nextSibling", "attributeName", "attributeNamespace", "oldValue" };
#define MR_NFIELDS ((int)(sizeof k_mr_fields / sizeof k_mr_fields[0]))

static void mr_set(JSContextHandle ctx, GCValue record, int field, GCValue v) {
    char key[40];
    snprintf(key, sizeof key, "__mr_%s", k_mr_fields[field]);
    JS_DefinePropertyValueStr(ctx, record, key, v, JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
}

static GCValue js_mutation_record_get(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv, int magic) {
    (void)argc; (void)argv;
    char key[40];
    snprintf(key, sizeof key, "__mr_%s", k_mr_fields[magic]);
    JSAtom a = JS_NewAtom(ctx, key), t = JS_NewAtom(ctx, "__mr_type");
    int own = JS_IsObject(this_val) ? JS_GetOwnProperty(ctx, NULL, this_val, t) : 0;
    JS_FreeAtom(ctx, t);
    if (own <= 0) {
        JS_FreeAtom(ctx, a);
        return JS_ThrowTypeError(ctx, "Illegal invocation");
    }
    GCValue v = JS_GetProperty(ctx, this_val, a);
    JS_FreeAtom(ctx, a);
    return v;
}

static GCValue js_mutation_record_ctor(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}

/* The MutationRecord interface (DOM 4.3.5) on the global. */
void mutation_record_install(JSContextHandle ctx, GCValue global) {
    GCValue proto = JS_NewObject(ctx);
    GCValue c = JS_NewCFunction2(ctx, js_mutation_record_ctor, "MutationRecord", 0, JS_CFUNC_constructor_or_func, 0);
    JS_SetConstructor(ctx, c, proto);
    for (int i = 0; i < MR_NFIELDS; i++) {
        char gn[48];
        snprintf(gn, sizeof gn, "get %s", k_mr_fields[i]);
        JSAtom a = JS_NewAtom(ctx, k_mr_fields[i]);
        JS_DefinePropertyGetSet(ctx, proto, a, JS_NewCFunctionMagic(ctx, js_mutation_record_get, gn, 0, JS_CFUNC_generic_magic, i),
                                JS_UNDEFINED, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
        JS_FreeAtom(ctx, a);
    }
    GCValue sym = JS_GetPropertyStr(ctx, global, "Symbol");
    JSAtom tag = JS_ValueToAtom(ctx, JS_GetPropertyStr(ctx, sym, "toStringTag"));
    JS_DefinePropertyValue(ctx, proto, tag, JS_NewString(ctx, "MutationRecord"), JS_PROP_CONFIGURABLE);
    JS_FreeAtom(ctx, tag);
    JS_DefinePropertyValueStr(ctx, global, "MutationRecord", c, JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
}

static GCValue mo_create_record_full(JSContextHandle ctx, GCValue target, GCValue added, GCValue removed,
                                const char *type, const char *attr_name, const char *old_value) {
    GCValue record = JS_NewObject(ctx);
    GCValue proto = JS_GetPropertyStr(ctx, JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "MutationRecord"), "prototype");
    if (JS_IsObject(proto)) JS_SetPrototype(ctx, record, proto);
    mr_set(ctx, record, 0, JS_NewString(ctx, type ? type : "childList"));
    mr_set(ctx, record, 1, target);
    mr_set(ctx, record, 2, added);
    mr_set(ctx, record, 3, removed);
    mr_set(ctx, record, 4, JS_NULL);
    mr_set(ctx, record, 5, JS_NULL);
    mr_set(ctx, record, 6, attr_name ? JS_NewString(ctx, attr_name) : JS_NULL);
    mr_set(ctx, record, 7, JS_NULL);
    mr_set(ctx, record, 8, old_value ? JS_NewString(ctx, old_value) : JS_NULL);
    return record;
}

static GCValue js_mutation_observer_job(JSContextHandle ctx, int argc, GCValue *argv);

static void mo_schedule_callback(JSContextHandle ctx, GCValue observer) {
    GCValue scheduled = JS_GetPropertyStr(ctx, observer, "__mo_scheduled");
    if (JS_ToBool(ctx, scheduled)) return;
    JS_SetPropertyStr(ctx, observer, "__mo_scheduled", JS_TRUE);
    /* (one microtask for them all: DOM "notify mutation observers") */
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue due = JS_GetPropertyStr(ctx, global, "__cyber_mo_due");
    bool queued = JS_IsArray(ctx, due);
    if (!queued) {
        due = JS_NewArray(ctx);
        JS_DefinePropertyValueStr(ctx, global, "__cyber_mo_due", due, JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    }
    uint32_t n = 0;
    JS_ToUint32(ctx, &n, JS_GetPropertyStr(ctx, due, "length"));
    JS_SetPropertyUint32(ctx, due, n, observer);
    if (!queued) JS_EnqueueJob(ctx, js_mutation_observer_job, 0, NULL);
}

static void mo_notify_one(JSContextHandle ctx, GCValue observer);

/* The ones due, oldest observer first. */
static GCValue js_mutation_observer_job(JSContextHandle ctx, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue due = JS_GetPropertyStr(ctx, global, "__cyber_mo_due");
    JS_DefinePropertyValueStr(ctx, global, "__cyber_mo_due", JS_UNDEFINED, JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    if (!JS_IsArray(ctx, due)) return JS_UNDEFINED;
    uint32_t n = 0;
    JS_ToUint32(ctx, &n, JS_GetPropertyStr(ctx, due, "length"));
    uint32_t *seq = malloc((n + 1) * sizeof(uint32_t));
    bool *done = calloc(n + 1, sizeof(bool));
    if (!seq || !done) { free(seq); free(done); return JS_UNDEFINED; }
    for (uint32_t i = 0; i < n; i++) JS_ToUint32(ctx, &seq[i], JS_GetPropertyStr(ctx, JS_GetPropertyUint32(ctx, due, i), "__mo_seq"));
    for (uint32_t k = 0; k < n; k++) {
        int best = -1;
        for (uint32_t i = 0; i < n; i++) if (!done[i] && (best < 0 || seq[i] < seq[best])) best = (int)i;
        done[best] = true;
        mo_notify_one(ctx, JS_GetPropertyUint32(ctx, due, (uint32_t)best));
    }
    free(seq);
    free(done);
    return JS_UNDEFINED;
}

static void mo_notify_one(JSContextHandle ctx, GCValue observer) {
    JS_SetPropertyStr(ctx, observer, "__mo_scheduled", JS_FALSE);
    mo_drop_transients(ctx, observer, JS_UNDEFINED);
    GCValue records = JS_GetPropertyStr(ctx, observer, "__mo_records");
    if (!JS_IsArray(ctx, records)) return;
    uint32_t nrec = 0;
    JS_ToUint32(ctx, &nrec, JS_GetPropertyStr(ctx, records, "length"));
    if (nrec == 0) return;          /* emptied by disconnect / takeRecords */
    JS_SetPropertyStr(ctx, observer, "__mo_records", JS_NewArray(ctx));
    GCValue callback = JS_GetPropertyStr(ctx, observer, "__mo_callback");
    if (JS_IsFunction(ctx, callback)) {
        GCValue call_args[2] = { records, observer };
        GCValue r = JS_Call(ctx, callback, observer, 2, call_args);
        if (JS_IsException(r)) {
            /* (reported in the callback's realm, HTML "report an exception") */
            GCValue exc = JS_GetException(ctx);
            JSContextHandle realm = JS_GetFunctionRealmOf(ctx, callback);
            if (!realm) realm = ctx;
            GCValue g = JS_GetGlobalObject(realm);
            GCValue report = JS_GetPropertyStr(realm, g, "reportError");
            if (JS_IsFunction(realm, report)) {
                GCValue rr = JS_Call(realm, report, g, 1, &exc);
                if (JS_IsException(rr)) JS_GetException(realm);
            }
        }
    }
}

static void mo_push_record(JSContextHandle ctx, GCValue observer, GCValue record) {
    GCValue records = JS_GetPropertyStr(ctx, observer, "__mo_records");
    if (!JS_IsArray(ctx, records)) records = JS_NewArray(ctx);
    GCValue len_val = JS_GetPropertyStr(ctx, records, "length");
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, len_val);
    JS_SetPropertyUint32(ctx, records, len, record);
    JS_SetPropertyStr(ctx, observer, "__mo_records", records);
}


static void mo_notify_child_list_now(JSContextHandle ctx, GCValue target, GCValue added, GCValue removed,
                                     GCValue prev, GCValue next);

/* Batched records (mo_batch_begin): per target, its added and removed nodes,
 * the previous sibling of the first change and the next of the last; held
 * by the global (__cyber_mo_batch) while the operation runs, as script can. */
static int g_mob_depth;
static bool g_mob_pending;

void mo_batch_begin(JSContextHandle ctx) {
    (void)ctx;
    g_mob_depth++;
}

static void mo_push_all(JSContextHandle ctx, GCValue to, GCValue from) {
    uint32_t n = 0, m = 0;
    JS_ToUint32(ctx, &n, JS_GetPropertyStr(ctx, from, "length"));
    JS_ToUint32(ctx, &m, JS_GetPropertyStr(ctx, to, "length"));
    for (uint32_t i = 0; i < n; i++) JS_SetPropertyUint32(ctx, to, m + i, JS_GetPropertyUint32(ctx, from, i));
}

static void mo_batch_deliver(JSContextHandle ctx) {
    if (!g_mob_pending) return;
    g_mob_pending = false;
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue batch = JS_GetPropertyStr(ctx, global, "__cyber_mo_batch");
    JS_SetPropertyStr(ctx, global, "__cyber_mo_batch", JS_UNDEFINED);
    uint32_t n = 0;
    if (!JS_IsArray(ctx, batch)) return;
    JS_ToUint32(ctx, &n, JS_GetPropertyStr(ctx, batch, "length"));
    for (uint32_t i = 0; i < n; i++) {
        GCValue e = JS_GetPropertyUint32(ctx, batch, i);
        mo_notify_child_list_now(ctx, JS_GetPropertyStr(ctx, e, "target"), JS_GetPropertyStr(ctx, e, "added"),
                                 JS_GetPropertyStr(ctx, e, "removed"), JS_GetPropertyStr(ctx, e, "prev"),
                                 JS_GetPropertyStr(ctx, e, "next"));
    }
}

/* The end of an operation: its records, then the scripts it inserted (they
 * run once the whole insertion is done: DOM "insert", post-connection steps). */
void mo_batch_end(JSContextHandle ctx) {
    if (g_mob_depth <= 0 || --g_mob_depth > 0) return;
    mo_batch_deliver(ctx);
    dom_post_insert_flush(ctx);
}

bool mo_batch_active(void) { return g_mob_depth > 0; }

/* DOM 4.2.3 "remove" step: each removed node gets a transient registration
 * of every subtree registration on the parent or above (observed until its
 * observer is next notified). */
static void mo_add_transients(JSContextHandle ctx, GCValue parent, GCValue removed, bool notify) {
    uint32_t nrem = 0;
    if (!JS_IsArray(ctx, removed)) return;
    JS_ToUint32(ctx, &nrem, JS_GetPropertyStr(ctx, removed, "length"));
    if (!nrem) return;
    GCValue reg = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyber_mo_registry");
    if (!JS_IsArray(ctx, reg)) return;
    uint32_t nobs = 0;
    JS_ToUint32(ctx, &nobs, JS_GetPropertyStr(ctx, reg, "length"));
    /* (the observers with a subtree registration at or above parent, from the cache; and the cache follows
     * the transient ones added here, not rebuilt for them: Gemini's turns, a removal each few changes, rebuilt
     * it from every registration's JS object each time) */
    MoCache *mc = nobs ? mo_cache(ctx, reg, nobs) : NULL;
    bool ev = mo_cache_eval(mc, mc ? dom_node_of(parent) : 0, 0, NULL, false);
    bool keep = ev;
    uint32_t v0 = g_mo_ver, nadd = 0;   /* (the version moves by the adds here alone, or the cache is rebuilt) */
    for (uint32_t o = 0; o < nobs; o++) {
        if (ev && mc->verdict[o] == 0) continue;
        GCValue obs = JS_GetPropertyUint32(ctx, reg, o);
        GCValue regs = JS_GetPropertyStr(ctx, obs, "__mo_regs");
        if (!JS_IsArray(ctx, regs)) continue;
        uint32_t n = 0;
        JS_ToUint32(ctx, &n, JS_GetPropertyStr(ctx, regs, "length"));
        for (uint32_t i = 0; i < n; i++) {         /* (the ones there now, not those added here) */
            GCValue r = JS_GetPropertyUint32(ctx, regs, i);
            GCValue opts = JS_GetPropertyStr(ctx, r, "options");
            if (!JS_ToBool(ctx, JS_GetPropertyStr(ctx, opts, "subtree"))) continue;
            if (!mo_node_contains(ctx, JS_GetPropertyStr(ctx, r, "target"), parent)) continue;
            for (uint32_t k = 0; k < nrem; k++) {
                GCValue t = JS_NewObject(ctx);
                JS_SetPropertyStr(ctx, t, "target", JS_GetPropertyUint32(ctx, removed, k));
                JS_SetPropertyStr(ctx, t, "options", opts);
                JS_SetPropertyStr(ctx, t, "transient", JS_TRUE);
                /* (of a transient one: where that one came from) */
                JS_SetPropertyStr(ctx, t, "source",
                                  JS_ToBool(ctx, JS_GetPropertyStr(ctx, r, "transient")) ? JS_GetPropertyStr(ctx, r, "source") : r);
                uint32_t len = 0;
                JS_ToUint32(ctx, &len, JS_GetPropertyStr(ctx, regs, "length"));
                JS_SetPropertyUint32(ctx, regs, len, t);
                mo_dirty();
                nadd++;
                if (keep) {
                    const MoCacheReg *src = mo_cache_reg_of(mc, (int)o, (int)i);
                    NodeId rn = dom_node_of(JS_GetPropertyUint32(ctx, removed, k));
                    if (!src || !mo_cache_add_transient(mc, (int)o, (int)len, rn, src)) keep = false;
                }
            }
            /* (it's next notified: then they go) */
            if (notify) mo_schedule_callback(ctx, obs);
        }
    }
    if (keep && g_mo_ver == v0 + nadd) mc->ver = g_mo_ver;
}

/* The observer's registrations without its transient ones (all of them,
 * or those whose source is source). */
static void mo_drop_transients(JSContextHandle ctx, GCValue observer, GCValue source) {
    GCValue regs = JS_GetPropertyStr(ctx, observer, "__mo_regs");
    if (!JS_IsArray(ctx, regs)) return;
    uint32_t n = 0, k = 0;
    JS_ToUint32(ctx, &n, JS_GetPropertyStr(ctx, regs, "length"));
    for (uint32_t i = 0; i < n; i++) {
        GCValue r = JS_GetPropertyUint32(ctx, regs, i);
        bool drop = JS_ToBool(ctx, JS_GetPropertyStr(ctx, r, "transient")) &&
                    (JS_IsUndefined(source) || JS_StrictEq(ctx, JS_GetPropertyStr(ctx, r, "source"), source));
        if (drop) continue;
        if (k != i) JS_SetPropertyUint32(ctx, regs, k, r);
        k++;
    }
    if (k != n) { JS_SetPropertyStr(ctx, regs, "length", JS_NewUint32(ctx, k)); mo_dirty(); }
}

void mo_note_removal(JSContextHandle ctx, GCValue parent, GCValue node) {
    GCValue reg = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyber_mo_registry");
    uint32_t nobs = 0;
    if (!JS_IsArray(ctx, reg) || JS_ToUint32(ctx, &nobs, JS_GetPropertyStr(ctx, reg, "length")) < 0 || !nobs) return;
    GCValue list = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, list, 0, node);
    mo_add_transients(ctx, parent, list, true);
}

void mo_notify_child_list(JSContextHandle ctx, GCValue target, GCValue added, GCValue removed, GCValue prev,
                          GCValue next) {
    mo_add_transients(ctx, target, removed, false);
    if (g_mob_depth <= 0) {
        mo_notify_child_list_now(ctx, target, added, removed, prev, next);
        return;
    }
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue batch = JS_GetPropertyStr(ctx, global, "__cyber_mo_batch");
    if (!JS_IsArray(ctx, batch)) {
        batch = JS_NewArray(ctx);
        JS_DefinePropertyValueStr(ctx, global, "__cyber_mo_batch", batch, JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    }
    g_mob_pending = true;
    uint32_t n = 0;
    JS_ToUint32(ctx, &n, JS_GetPropertyStr(ctx, batch, "length"));
    GCValue e = JS_UNDEFINED;
    for (uint32_t i = 0; i < n && JS_IsUndefined(e); i++) {
        GCValue x = JS_GetPropertyUint32(ctx, batch, i);
        if (JS_StrictEq(ctx, JS_GetPropertyStr(ctx, x, "target"), target)) e = x;
    }
    if (JS_IsUndefined(e)) {
        e = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, e, "target", target);
        JS_SetPropertyStr(ctx, e, "added", JS_NewArray(ctx));
        JS_SetPropertyStr(ctx, e, "removed", JS_NewArray(ctx));
        JS_SetPropertyStr(ctx, e, "prev", prev);
        JS_SetPropertyUint32(ctx, batch, n, e);
    }
    mo_push_all(ctx, JS_GetPropertyStr(ctx, e, "added"), added);
    mo_push_all(ctx, JS_GetPropertyStr(ctx, e, "removed"), removed);
    JS_SetPropertyStr(ctx, e, "next", next);
}

static void mo_notify_child_list_now(JSContextHandle ctx, GCValue target, GCValue added, GCValue removed,
                                     GCValue prev, GCValue next) {
    GCValue reg = mo_registry(ctx);
    GCValue len_val = JS_GetPropertyStr(ctx, reg, "length");
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, len_val);
    MoCache *mc = len ? mo_cache(ctx, reg, len) : NULL;
    NodeId tn = mc ? dom_node_of(target) : 0;
    bool ev_ = mo_cache_eval(mc, tn, MOC_CHILD, NULL, false);
    for (uint32_t i = 0; i < len; i++) {
        bool wo_;
        int tk_ = ev_ ? mo_cache_verdict(mc, (int)i, &wo_) : -1;
        if (tk_ == 0) continue;
        GCValue observer = JS_GetPropertyUint32(ctx, reg, i);
        if (tk_ == 1 || mo_observer_interested(ctx, observer, target, "childList")) {
            GCValue record = mo_create_record_full(ctx, target, added, removed, "childList", NULL, NULL);
            mr_set(ctx, record, 4, JS_IsObject(prev) ? prev : JS_NULL);
            mr_set(ctx, record, 5, JS_IsObject(next) ? next : JS_NULL);
            mo_push_record(ctx, observer, record);
            mo_schedule_callback(ctx, observer);
        }
    }
}

void mo_notify_character_data(JSContextHandle ctx, GCValue target, const char *old_value) {
    GCValue reg = mo_registry(ctx);
    GCValue len_val = JS_GetPropertyStr(ctx, reg, "length");
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, len_val);
    MoCache *mc = len ? mo_cache(ctx, reg, len) : NULL;
    NodeId tn = mc ? dom_node_of(target) : 0;
    bool ev_ = mo_cache_eval(mc, tn, MOC_CDATA, NULL, false);
    for (uint32_t i = 0; i < len; i++) {
        bool want_old;
        int tk_ = ev_ ? mo_cache_verdict(mc, (int)i, &want_old) : -1;
        if (tk_ == 0) continue;
        GCValue observer = JS_GetPropertyUint32(ctx, reg, i);
        if (tk_ == 1 || mo_match(ctx, observer, target, "characterData", NULL, false, "characterDataOldValue", &want_old)) {
            GCValue empty = JS_NewArray(ctx);
            GCValue record = mo_create_record_full(ctx, target, empty, empty, "characterData", NULL,
                                                   want_old ? old_value : NULL);
            mo_push_record(ctx, observer, record);
            mo_schedule_callback(ctx, observer);
        }
    }
}

void mo_notify_attribute(JSContextHandle ctx, GCValue target, const char *name, const char *old_value) {
    mo_notify_attribute_ns(ctx, target, name, NULL, old_value);
}

/* (ns: the attribute's namespace, the record's attributeNamespace; NULL none) */
void mo_notify_attribute_ns(JSContextHandle ctx, GCValue target, const char *name, const char *ns,
                            const char *old_value) {
    GCValue reg = mo_registry(ctx);
    GCValue len_val = JS_GetPropertyStr(ctx, reg, "length");
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, len_val);
    MoCache *mc = len ? mo_cache(ctx, reg, len) : NULL;
    NodeId tn = mc ? dom_node_of(target) : 0;
    bool ev_ = mo_cache_eval(mc, tn, MOC_ATTR, name ? name : "", ns != NULL);
    for (uint32_t i = 0; i < len; i++) {
        bool want_old;
        int tk_ = ev_ ? mo_cache_verdict(mc, (int)i, &want_old) : -1;
        if (tk_ == 0) continue;
        GCValue observer = JS_GetPropertyUint32(ctx, reg, i);
        if (tk_ == 1 || mo_match(ctx, observer, target, "attributes", name ? name : "", ns != NULL, "attributeOldValue", &want_old)) {
            GCValue empty = JS_NewArray(ctx);
            GCValue record = mo_create_record_full(ctx, target, empty, empty, "attributes", name,
                                                   want_old ? old_value : NULL);
            if (ns) mr_set(ctx, record, 7, JS_NewString(ctx, ns));
            mo_push_record(ctx, observer, record);
            mo_schedule_callback(ctx, observer);
        }
    }
}

const JSCFunctionListEntry js_mutation_observer_proto_funcs[] = {
    JS_CFUNC_DEF("observe", 2, js_mutation_observer_observe),
    JS_CFUNC_DEF("disconnect", 0, js_mutation_observer_disconnect),
    JS_CFUNC_DEF("takeRecords", 0, js_mutation_observer_takeRecords),
};
const size_t js_mutation_observer_proto_funcs_count = sizeof(js_mutation_observer_proto_funcs) / sizeof(js_mutation_observer_proto_funcs[0]);

// ============================================================================
// queueMicrotask Implementation
// ============================================================================

GCValue js_queue_microtask(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
        return JS_ThrowTypeError(ctx, "queueMicrotask requires a function");
    }

    GCValue global = JS_GetGlobalObject(ctx);

    // Prefer Promise.resolve().then(callback) for real microtask timing.
    GCValue promise_ctor = JS_GetPropertyStr(ctx, global, "Promise");
    if (JS_IsFunction(ctx, promise_ctor)) {
        GCValue resolve = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
        if (JS_IsFunction(ctx, resolve)) {
            GCValue p = JS_Call(ctx, resolve, promise_ctor, 0, NULL);
            if (!JS_IsException(p)) {
                GCValue then_fn = JS_GetPropertyStr(ctx, p, "then");
                if (JS_IsFunction(ctx, then_fn)) {
                    GCValue args[1] = { argv[0] };
                    JS_Call(ctx, then_fn, p, 1, args);
                    return JS_UNDEFINED;
                }
            }
        }
    }

    // Fallback to a zero-delay timer.
    GCValue set_timeout = JS_GetPropertyStr(ctx, global, "setTimeout");
    if (JS_IsFunction(ctx, set_timeout)) {
        GCValue args[2] = { argv[0], JS_NewInt32(ctx, 0) };
        JS_Call(ctx, set_timeout, global, 2, args);
    }
    return JS_UNDEFINED;
}

// ============================================================================
// ResizeObserver Implementation
// ============================================================================

// ResizeObserverData struct is defined in browser_api_impl_types.h

void js_resize_observer_finalizer(JSRuntimeHandle rt, GCValue val) {
    // ResizeObserverData memory is managed by GC, no manual cleanup needed
    (void)rt;
    (void)val;
}

void js_resize_observer_mark(JSRuntimeHandle rt, GCValue val, JS_MarkFunc *mark_func) {
    GCHandle ro_handle = JS_GetOpaqueHandle(val, js_resize_observer_class_id);
    if (ro_handle == GC_HANDLE_NULL) return;
    mark_func(rt, ro_handle);
    ResizeObserverData *ro = (ResizeObserverData *)gc_deref(ro_handle);
    if (!ro) return;
    JS_MarkValue(rt, ro->callback, mark_func);
}

JSClassDef js_resize_observer_class_def = {
    .class_name = "ResizeObserver",
    .finalizer = js_resize_observer_finalizer,
    .gc_mark   = js_resize_observer_mark,
};

// ResizeObserver constructor
GCValue js_resize_observer_constructor(JSContextHandle ctx, GCValue new_target, int argc, GCValue *argv) {
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
        return JS_ThrowTypeError(ctx, "ResizeObserver constructor requires a callback function");
    }
    
    ResizeObserverDataHandle ro = resize_observer_create(ctx, argv[0]);
    if (SAFE_IS_NULL(ro)) return JS_ThrowTypeError(ctx, "Invalid ResizeObserver");
    
    GCValue obj = JS_NewObjectClass(ctx, js_resize_observer_class_id);
    JS_SetOpaqueHandle(obj, ro);
    return obj;
}

static GCValue js_resize_observer_make_size(JSContextHandle ctx, double w, double h) {
    GCValue size = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, size, "inlineSize", JS_NewFloat64(ctx, w));
    JS_SetPropertyStr(ctx, size, "blockSize", JS_NewFloat64(ctx, h));
    return size;
}

static GCValue js_resize_observer_targets(JSContextHandle ctx, GCValue observer) {
    GCValue targets = JS_GetPropertyStr(ctx, observer, "__ro_targets");
    if (!JS_IsArray(ctx, targets)) {
        targets = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, observer, "__ro_targets", targets);
    }
    return targets;
}

static bool js_observer_targets_contains(JSContextHandle ctx, GCValue targets, GCValue target) {
    GCValue len_val = JS_GetPropertyStr(ctx, targets, "length");
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, len_val);
    for (uint32_t i = 0; i < len; i++) {
        GCValue item = JS_GetPropertyUint32(ctx, targets, i);
        if (JS_StrictEq(ctx, item, target)) return true;
    }
    return false;
}

static GCValue js_resize_observer_make_entry(JSContextHandle ctx, GCValue target) {
    GCValue rect = js_element_getBoundingClientRect(ctx, target, 0, NULL);
    double w = 0.0, h = 0.0;
    GCValue wv = JS_GetPropertyStr(ctx, rect, "width");
    GCValue hv = JS_GetPropertyStr(ctx, rect, "height");
    JS_ToFloat64(ctx, &w, wv);
    JS_ToFloat64(ctx, &h, hv);

    GCValue entry = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, entry, "target", target);
    JS_SetPropertyStr(ctx, entry, "contentRect", rect);

    GCValue sizes = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, sizes, 0, js_resize_observer_make_size(ctx, w, h));
    JS_SetPropertyStr(ctx, entry, "borderBoxSize", sizes);
    JS_SetPropertyStr(ctx, entry, "contentBoxSize", sizes);
    JS_SetPropertyStr(ctx, entry, "devicePixelContentBoxSize", sizes);
    return entry;
}

static GCValue js_resize_observer_job(JSContextHandle ctx, int argc, GCValue *argv) {
    if (argc < 1) return JS_UNDEFINED;
    GCValue observer = argv[0];
    JS_SetPropertyStr(ctx, observer, "__ro_scheduled", JS_FALSE);
    ResizeObserverDataHandle ro = JS_GetOpaqueHandle2(ctx, observer, js_resize_observer_class_id);
    if (SAFE_IS_NULL(ro)) return JS_UNDEFINED;
    GCValue cb = SAFE_GET_OR(ro, ResizeObserverDataHandle, callback, JS_NULL);
    if (!JS_IsFunction(ctx, cb)) return JS_UNDEFINED;

    GCValue targets = js_resize_observer_targets(ctx, observer);
    if (!JS_IsArray(ctx, targets)) return JS_UNDEFINED;

    GCValue len_val = JS_GetPropertyStr(ctx, targets, "length");
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, len_val);

    /* Only targets whose size differs from the last one reported to this
     * observer (every target once after observe()), as the spec's "active
     * observations"; every observe() used to report all targets again. */
    GCValue last = JS_GetPropertyStr(ctx, observer, "__ro_last");
    if (!JS_IsArray(ctx, last)) {
        last = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, observer, "__ro_last", last);
    }
    GCValue entries = JS_NewArray(ctx);
    uint32_t n = 0;
    for (uint32_t i = 0; i < len; i++) {
        GCValue target = JS_GetPropertyUint32(ctx, targets, i);
        GCValue entry = js_resize_observer_make_entry(ctx, target);
        double w = 0.0, h = 0.0, pw = -1.0, ph = -1.0;
        GCValue rect = JS_GetPropertyStr(ctx, entry, "contentRect");
        JS_ToFloat64(ctx, &w, JS_GetPropertyStr(ctx, rect, "width"));
        JS_ToFloat64(ctx, &h, JS_GetPropertyStr(ctx, rect, "height"));
        GCValue prev = JS_GetPropertyUint32(ctx, last, i);
        if (JS_IsArray(ctx, prev)) {
            JS_ToFloat64(ctx, &pw, JS_GetPropertyUint32(ctx, prev, 0));
            JS_ToFloat64(ctx, &ph, JS_GetPropertyUint32(ctx, prev, 1));
        }
        if (pw == w && ph == h) continue;
        GCValue sz = JS_NewArray(ctx);
        JS_SetPropertyUint32(ctx, sz, 0, JS_NewFloat64(ctx, w));
        JS_SetPropertyUint32(ctx, sz, 1, JS_NewFloat64(ctx, h));
        JS_SetPropertyUint32(ctx, last, i, sz);
        JS_SetPropertyUint32(ctx, entries, n++, entry);
    }
    if (n == 0) return JS_UNDEFINED;
    GCValue args[2] = { entries, observer };
    JS_Call(ctx, cb, JS_UNDEFINED, 2, args);
    return JS_UNDEFINED;
}

static void js_resize_observer_schedule(JSContextHandle ctx, GCValue observer) {
    GCValue scheduled = JS_GetPropertyStr(ctx, observer, "__ro_scheduled");
    if (JS_ToBool(ctx, scheduled)) return;
    JS_SetPropertyStr(ctx, observer, "__ro_scheduled", JS_TRUE);
    GCValue args[1] = { observer };
    JS_EnqueueJob(ctx, js_resize_observer_job, 1, args);
}

static bool ro_size_changed(JSContextHandle ctx, GCValue observer) {
    GCValue targets = js_resize_observer_targets(ctx, observer);
    GCValue seen_sizes = JS_GetPropertyStr(ctx, observer, "__ro_last");
    if (!JS_IsArray(ctx, targets) || !JS_IsArray(ctx, seen_sizes)) return false;
    uint32_t n = 0;
    JS_ToUint32(ctx, &n, JS_GetPropertyStr(ctx, targets, "length"));
    for (uint32_t i = 0; i < n; i++) {
        double w, h, pw = -1.0, ph = -1.0;
        if (!layout_query_box_size(dom_node_of(JS_GetPropertyUint32(ctx, targets, i)), &w, &h)) continue;
        GCValue prev = JS_GetPropertyUint32(ctx, seen_sizes, i);
        if (JS_IsArray(ctx, prev)) {
            JS_ToFloat64(ctx, &pw, JS_GetPropertyUint32(ctx, prev, 0));
            JS_ToFloat64(ctx, &ph, JS_GetPropertyUint32(ctx, prev, 1));
        }
        if (fabs(pw - w) >= 1.0 || fabs(ph - h) >= 1.0) return true;
    }
    return false;
}

/* Called from the event loop: the observers look at their targets again when
 * layout may have moved them ("gather active resize observations"). */
int resize_observers_tick(JSContextHandle ctx) {
    static uint64_t seen;
    static unsigned long long last;
    /* (a change, or a frame: an animation changes sizes without a change) */
    uint64_t version = g_frame_layouts + g_dom_relayout_requests;
    if (seen == version) return 0;
    unsigned long long now = (unsigned long long)page_clock_now_ms();
    if (now - last < 100) return 0;
    GCValue reg = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyber_ro_observers");
    if (!JS_IsArray(ctx, reg)) return 0;
    last = now;
    seen = version;
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, JS_GetPropertyStr(ctx, reg, "length"));
    if (!len) return 0;
    /* (the sizes of the layout up to now; a report, with what it takes to make
     * one, is only for what changed) */
    layout_api_update_sizes(ctx);
    for (uint32_t i = 0; i < len; i++) {
        GCValue observer = JS_GetPropertyUint32(ctx, reg, i);
        if (ro_size_changed(ctx, observer)) js_resize_observer_schedule(ctx, observer);
    }
    return 0;
}

static void ro_register(JSContextHandle ctx, GCValue observer) {
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue reg = JS_GetPropertyStr(ctx, global, "__cyber_ro_observers");
    if (!JS_IsArray(ctx, reg)) {
        reg = JS_NewArray(ctx);
        JSAtom a = JS_NewAtom(ctx, "__cyber_ro_observers");
        JS_DefinePropertyValue(ctx, global, a, reg, JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
        JS_FreeAtom(ctx, a);
    }
    if (js_observer_targets_contains(ctx, reg, observer)) return;
    uint32_t n = 0;
    JS_ToUint32(ctx, &n, JS_GetPropertyStr(ctx, reg, "length"));
    JS_SetPropertyUint32(ctx, reg, n, observer);
}

// ResizeObserver.prototype.observe(target)
GCValue js_resize_observer_observe(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (argc < 1) return JS_UNDEFINED;
    GCValue target = argv[0];
    ResizeObserverDataHandle ro = JS_GetOpaqueHandle2(ctx, this_val, js_resize_observer_class_id);
    if (SAFE_IS_NULL(ro)) return JS_UNDEFINED;
    GCValue cb = SAFE_GET_OR(ro, ResizeObserverDataHandle, callback, JS_NULL);
    if (!JS_IsFunction(ctx, cb)) return JS_UNDEFINED;

    GCValue targets = js_resize_observer_targets(ctx, this_val);
    if (!js_observer_targets_contains(ctx, targets, target)) {
        GCValue len_val = JS_GetPropertyStr(ctx, targets, "length");
        uint32_t len = 0;
        JS_ToUint32(ctx, &len, len_val);
        JS_SetPropertyUint32(ctx, targets, len, target);
    }
    ro_register(ctx, this_val);
    js_resize_observer_schedule(ctx, this_val);
    return JS_UNDEFINED;
}

// ResizeObserver.prototype.unobserve(target)
GCValue js_resize_observer_unobserve(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (argc < 1) return JS_UNDEFINED;
    GCValue target = argv[0];
    GCValue targets = JS_GetPropertyStr(ctx, this_val, "__ro_targets");
    if (!JS_IsArray(ctx, targets)) return JS_UNDEFINED;
    GCValue len_val = JS_GetPropertyStr(ctx, targets, "length");
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, len_val);
    /* Last reported sizes, kept parallel to the targets. */
    GCValue last = JS_GetPropertyStr(ctx, this_val, "__ro_last");
    bool has_last = JS_IsArray(ctx, last);
    for (int i = (int)len - 1; i >= 0; i--) {
        GCValue item = JS_GetPropertyUint32(ctx, targets, (uint32_t)i);
        if (JS_StrictEq(ctx, item, target)) {
            for (uint32_t j = (uint32_t)i; j + 1 < len; j++) {
                GCValue next = JS_GetPropertyUint32(ctx, targets, j + 1);
                JS_SetPropertyUint32(ctx, targets, j, next);
                if (has_last) JS_SetPropertyUint32(ctx, last, j, JS_GetPropertyUint32(ctx, last, j + 1));
            }
            JS_SetPropertyStr(ctx, targets, "length", JS_NewInt32(ctx, (int32_t)(len - 1)));
            if (has_last) JS_SetPropertyStr(ctx, last, "length", JS_NewInt32(ctx, (int32_t)(len - 1)));
            break;
        }
    }
    return JS_UNDEFINED;
}

// ResizeObserver.prototype.disconnect()
GCValue js_resize_observer_disconnect(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    JS_SetPropertyStr(ctx, this_val, "__ro_targets", JS_NewArray(ctx));
    JS_SetPropertyStr(ctx, this_val, "__ro_last", JS_NewArray(ctx));
    JS_SetPropertyStr(ctx, this_val, "__ro_scheduled", JS_FALSE);
    return JS_UNDEFINED;
}

const JSCFunctionListEntry js_resize_observer_proto_funcs[] = {
    JS_CFUNC_DEF("observe", 1, js_resize_observer_observe),
    JS_CFUNC_DEF("unobserve", 1, js_resize_observer_unobserve),
    JS_CFUNC_DEF("disconnect", 0, js_resize_observer_disconnect),
};
const size_t js_resize_observer_proto_funcs_count = sizeof(js_resize_observer_proto_funcs) / sizeof(js_resize_observer_proto_funcs[0]);

// ============================================================================
// IntersectionObserver Implementation
// ============================================================================

// IntersectionObserverData struct is defined in browser_api_impl_types.h

void js_intersection_observer_finalizer(JSRuntimeHandle rt, GCValue val) {
    // IntersectionObserverData memory is managed by GC, no manual cleanup needed
    (void)rt;
    (void)val;
}

void js_intersection_observer_mark(JSRuntimeHandle rt, GCValue val,
                                   JS_MarkFunc *mark_func) {
    GCHandle io_handle = JS_GetOpaqueHandle(val, js_intersection_observer_class_id);
    if (io_handle == GC_HANDLE_NULL) return;

    /* Keep the IntersectionObserver data object alive. */
    mark_func(rt, io_handle);

    IntersectionObserverData *io = (IntersectionObserverData *)gc_deref(io_handle);
    if (!io) return;

    /* Mark callback and root so they are not collected. */
    JS_MarkValue(rt, io->callback, mark_func);
    JS_MarkValue(rt, io->root, mark_func);
}

JSClassDef js_intersection_observer_class_def = {
    .class_name = "IntersectionObserver",
    .finalizer = js_intersection_observer_finalizer,
    .gc_mark   = js_intersection_observer_mark,
};

// IntersectionObserver constructor
GCValue js_intersection_observer_constructor(JSContextHandle ctx, GCValue new_target, int argc, GCValue *argv) {
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
        return JS_ThrowTypeError(ctx, "IntersectionObserver constructor requires a callback function");
    }
    
    IntersectionObserverDataHandle io = intersection_observer_create(ctx, argv[0]);
    if (SAFE_IS_NULL(io)) return JS_ThrowTypeError(ctx, "Invalid IntersectionObserver");
    
    // Parse options if provided
    if (argc > 1 && JS_IsObject(argv[1])) {
        GCValue root_val = JS_GetPropertyStr(ctx, argv[1], "root");
        if (!JS_IsUndefined(root_val) && !JS_IsNull(root_val)) {
            SAFE_SET(io, IntersectionObserverDataHandle, root, root_val);
        }

        GCValue margin_val = JS_GetPropertyStr(ctx, argv[1], "rootMargin");
        const char *margin = JS_ToCString(ctx, margin_val);
        if (margin) {
            SAFE_SET_STR(io, IntersectionObserverDataHandle, rootMargin, margin);
        }

    }

    GCValue obj = JS_NewObjectClass(ctx, js_intersection_observer_class_id);
    JS_SetOpaqueHandle(obj, io);

    /* thresholds: a number or a list, those in [0, 1] sorted (default [0]) */
    GCValue t = argc > 1 && JS_IsObject(argv[1]) ? JS_GetPropertyStr(ctx, argv[1], "threshold") : JS_UNDEFINED;
    double th[64];
    int nt = 0;
    uint32_t len = 1;
    bool list = JS_IsArray(ctx, t);
    if (list) JS_ToUint32(ctx, &len, JS_GetPropertyStr(ctx, t, "length"));
    for (uint32_t i = 0; !JS_IsUndefined(t) && i < len && nt < 64; i++) {
        double v;
        if (JS_ToFloat64(ctx, &v, list ? JS_GetPropertyUint32(ctx, t, i) : t)) return JS_EXCEPTION;
        if (v >= 0 && v <= 1) {
            int k = nt++;
            while (k > 0 && th[k - 1] > v) { th[k] = th[k - 1]; k--; }     /* (sorted as they come) */
            th[k] = v;
        }
    }
    if (!nt) th[nt++] = 0;
    GCValue l = JS_NewArray(ctx), pub = JS_NewArray(ctx);
    for (int i = 0; i < nt; i++) {
        JS_SetPropertyUint32(ctx, l, (uint32_t)i, JS_NewFloat64(ctx, th[i]));
        JS_SetPropertyUint32(ctx, pub, (uint32_t)i, JS_NewFloat64(ctx, th[i]));
    }
    GCValue freeze = JS_GetPropertyStr(ctx, JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "Object"), "freeze");
    if (JS_IsFunction(ctx, freeze)) JS_Call(ctx, freeze, JS_UNDEFINED, 1, &pub);
    JS_DefinePropertyValueStr(ctx, obj, "__io_thresholds", l, JS_PROP_WRITABLE);
    JS_DefinePropertyValueStr(ctx, obj, "thresholds", pub, JS_PROP_ENUMERABLE);
    GCValue root = SAFE_GET_OR(io, IntersectionObserverDataHandle, root, JS_NULL);
    JS_SetPropertyStr(ctx, obj, "root", JS_IsObject(root) ? root : JS_NULL);
    char margin[32] = "";
    IntersectionObserverData *iod = (IntersectionObserverData *)gc_deref(io);
    if (iod) snprintf(margin, sizeof(margin), "%s", iod->rootMargin);
    JS_SetPropertyStr(ctx, obj, "rootMargin", JS_NewString(ctx, margin[0] ? margin : "0px 0px 0px 0px"));
    return obj;
}

static GCValue js_intersection_observer_targets(JSContextHandle ctx, GCValue observer) {
    GCValue targets = JS_GetPropertyStr(ctx, observer, "__io_targets");
    if (!JS_IsArray(ctx, targets)) {
        targets = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, observer, "__io_targets", targets);
    }
    return targets;
}

/* A DOMRect object for (x, y, w, h). */
static GCValue io_rect(JSContextHandle ctx, double x, double y, double w, double h) {
    DOMRectDataHandle rect = dom_rect_create();
    if (SAFE_IS_NULL(rect)) return JS_NULL;
    SAFE_SET(rect, DOMRectDataHandle, x, x);
    SAFE_SET(rect, DOMRectDataHandle, y, y);
    SAFE_SET(rect, DOMRectDataHandle, width, w);
    SAFE_SET(rect, DOMRectDataHandle, height, h);
    dom_rect_compute_bounds(rect);
    GCValue obj = JS_NewObjectClass(ctx, js_dom_rect_class_id);
    JS_SetOpaqueHandle(obj, rect);
    return obj;
}

/* rootMargin ("10px 20% ..." 1-4 values, px or % of the root size) applied
 * to the root rect: out[0..3] = top, right, bottom, left growth. */
static void io_root_margin(const char *m, double rw, double rh, double out[4]) {
    double v[4] = {0, 0, 0, 0};
    int n = 0;
    const char *p = m;
    while (p && *p && n < 4) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        char *end = NULL;
        /* (not the C runtime's: its lock made this ~3% of YouTube's watch page load, once per target per tick) */
        double d = cb_strtod(p, &end);
        if (end == p) break;
        bool pct = *end == '%';
        while (*end && *end != ' ' && *end != '\t') end++;
        /* top/bottom % of height, left/right % of width (sides 0..3). */
        v[n] = pct ? d / 100.0 * ((n % 2 == 0) ? rh : rw) : d;
        n++;
        p = end;
    }
    if (n == 1) { v[1] = v[2] = v[3] = v[0]; }
    else if (n == 2) { v[2] = v[0]; v[3] = v[1]; }
    else if (n == 3) { v[3] = v[1]; }
    for (int i = 0; i < 4; i++) out[i] = v[i];
}

/* Entry for `target` against `observer`'s root, and the threshold state it
 * is in (-1: not intersecting; else 1 + the number of thresholds at or below
 * the ratio).  Targets without a layout box never intersect. */
/* (el.getBoundingClientRect(), as a box) */
static bool io_bcr_box(JSContextHandle ctx, GCValue el, LayoutQueryBox *out) {
    GCValue f = JS_GetPropertyStr(ctx, el, "getBoundingClientRect");
    if (!JS_IsFunction(ctx, f)) return false;
    GCValue r = JS_Call(ctx, f, el, 0, NULL);
    if (JS_IsException(r)) { JS_GetException(ctx); return false; }
    memset(out, 0, sizeof *out);
    JS_ToFloat64(ctx, &out->x, JS_GetPropertyStr(ctx, r, "left"));
    JS_ToFloat64(ctx, &out->y, JS_GetPropertyStr(ctx, r, "top"));
    JS_ToFloat64(ctx, &out->width, JS_GetPropertyStr(ctx, r, "width"));
    JS_ToFloat64(ctx, &out->height, JS_GetPropertyStr(ctx, r, "height"));
    return true;
}
/* (el's overflow other than visible: a content clip) */
static bool io_clips(JSContextHandle ctx, GCValue el) {
    GCValue g = JS_GetGlobalObject(ctx);
    GCValue gcs = JS_GetPropertyStr(ctx, g, "getComputedStyle");
    if (!JS_IsFunction(ctx, gcs)) return false;
    GCValue cs = JS_Call(ctx, gcs, g, 1, &el);
    if (JS_IsException(cs)) { JS_GetException(ctx); return false; }
    bool clip = false;
    /* (a table: overflow not its, CSS Tables 3.1 global style overrides) */
    {
        const char *dv = JS_ToCString(ctx, JS_GetPropertyStr(ctx, cs, "display"));
        bool tbl = dv && strstr(dv, "table");
        if (dv) JS_FreeCString(ctx, dv);
        if (tbl) return false;
    }
    static const char *const k[] = { "overflowX", "overflowY" };
    for (int i = 0; i < 2 && !clip; i++) {
        const char *v = JS_ToCString(ctx, JS_GetPropertyStr(ctx, cs, k[i]));
        if (v) { clip = strcmp(v, "visible") != 0; JS_FreeCString(ctx, v); }
    }
    return clip;
}
/* (pst: the state last reported; the same again, JS_UNDEFINED: no entry made) */
static GCValue io_compute(JSContextHandle ctx, GCValue observer, GCValue target, int *state, int pst) {
    IntersectionObserverDataHandle io = JS_GetOpaqueHandle2(ctx, observer, js_intersection_observer_class_id);
    LayoutQueryBox tb;
    bool has_box = layout_query_element_box(ctx, target, &tb);
    /* (an SVG element with no box of its own in the layout (its shapes, groups): its bounding client rect) */
    if (dom_node_of(target) && dom_ns(dom_node_of(target)) == DOM_NS_SVG && dom_is_connected(dom_node_of(target)))
        has_box = io_bcr_box(ctx, target, &tb);

    double rx = 0, ry = 0, rw = 0, rh = 0;
    GCValue root = SAFE_IS_NULL(io) ? JS_NULL : SAFE_GET_OR(io, IntersectionObserverDataHandle, root, JS_NULL);
    bool root_ok = true;
    if (JS_IsObject(root) && dom_node_of(root) && dom_kind(dom_node_of(root)) == DOM_K_ELEMENT) {
        LayoutQueryBox rb;
        root_ok = layout_query_element_box(ctx, root, &rb);
        rx = rb.x; ry = rb.y; rw = rb.width; rh = rb.height;
        /* (a root that clips its content: its padding area, IntersectionObserver "root intersection rectangle") */
        if (root_ok && io_clips(ctx, root)) {
            rx += rb.border_left; ry += rb.border_top;
            rw -= rb.border_left + rb.border_right; rh -= rb.border_top + rb.border_bottom;
            if (rw < 0) rw = 0;
            if (rh < 0) rh = 0;
        }
    } else {
        GCValue global = JS_GetGlobalObject(ctx);
        JS_ToFloat64(ctx, &rw, JS_GetPropertyStr(ctx, global, "innerWidth"));
        JS_ToFloat64(ctx, &rh, JS_GetPropertyStr(ctx, global, "innerHeight"));
    }
    char margin[32] = "";
    IntersectionObserverData *iod = SAFE_IS_NULL(io) ? NULL : (IntersectionObserverData *)gc_deref(io);
    if (iod) snprintf(margin, sizeof(margin), "%s", iod->rootMargin);
    double m[4];
    io_root_margin(margin, rw, rh, m);
    double l = rx - m[3], t = ry - m[0], r = rx + rw + m[1], b = ry + rh + m[2];

    double ix0 = tb.x > l ? tb.x : l, iy0 = tb.y > t ? tb.y : t;
    double ix1 = tb.x + tb.width < r ? tb.x + tb.width : r;
    double iy1 = tb.y + tb.height < b ? tb.y + tb.height : b;
    /* (what the boxes on the way to the root clip isn't seen) */
    double clips[16][4];
    int nclips = has_box && root_ok
        ? layout_query_clip_rects(ctx, target, JS_IsObject(root) ? dom_node_of(root) : 0, clips, 16) : 0;
    for (int c = 0; c < nclips; c++) {
        if (clips[c][0] > ix0) ix0 = clips[c][0];
        if (clips[c][1] > iy0) iy0 = clips[c][1];
        if (clips[c][2] < ix1) ix1 = clips[c][2];
        if (clips[c][3] < iy1) iy1 = clips[c][3];
    }
    /* Edge-adjacent intersections count (zero-area targets inside the root). */
    bool hit = has_box && root_ok && ix1 >= ix0 && iy1 >= iy0;
    double area = tb.width * tb.height;
    double iw = hit ? ix1 - ix0 : 0.0, ih = hit ? iy1 - iy0 : 0.0;
    double ratio = !hit ? 0.0 : (area > 0.0 ? (iw * ih) / area : 1.0);

    int st = -1;
    if (hit) {
        st = 1;
        GCValue th = JS_GetPropertyStr(ctx, observer, "__io_thresholds");
        uint32_t n = 0;
        JS_ToUint32(ctx, &n, JS_GetPropertyStr(ctx, th, "length"));
        for (uint32_t i = 0; i < n; i++) {
            double tv = 0.0;
            JS_ToFloat64(ctx, &tv, JS_GetPropertyUint32(ctx, th, i));
            if (ratio >= tv && !(tv > 0.0 && ratio == 0.0)) st++;
        }
    }
    *state = st;
    if (st == pst) return JS_UNDEFINED;

    /* An IntersectionObserverEntry: own data properties (its prototype has
     * accessors for feature checks, which plain assignment would hit). */
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue ctor = JS_GetPropertyStr(ctx, global, "IntersectionObserverEntry");
    GCValue proto = JS_IsFunction(ctx, ctor) ? JS_GetPropertyStr(ctx, ctor, "prototype") : JS_UNDEFINED;
    GCValue entry = JS_IsObject(proto) ? JS_NewObjectProto(ctx, proto) : JS_NewObject(ctx);
    JS_DefinePropertyValueStr(ctx, entry, "time", JS_NewFloat64(ctx, page_clock_now_ms()), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, entry, "rootBounds", io_rect(ctx, l, t, r - l, b - t), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, entry, "boundingClientRect", io_rect(ctx, tb.x, tb.y, tb.width, tb.height), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, entry, "intersectionRect", io_rect(ctx, hit ? ix0 : 0, hit ? iy0 : 0, iw, ih), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, entry, "isIntersecting", JS_NewBool(ctx, hit), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, entry, "intersectionRatio", JS_NewFloat64(ctx, ratio), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, entry, "target", target, JS_PROP_C_W_E);
    return entry;
}

/* Deliver entries for the targets whose threshold state changed since the
 * last delivery (every target once after observe()); whether it called the
 * callback. */
static bool io_update(JSContextHandle ctx, GCValue observer) {
    IntersectionObserverDataHandle io = JS_GetOpaqueHandle2(ctx, observer, js_intersection_observer_class_id);
    if (SAFE_IS_NULL(io)) return false;
    GCValue cb = SAFE_GET_OR(io, IntersectionObserverDataHandle, callback, JS_NULL);
    if (!JS_IsFunction(ctx, cb)) return false;
    GCValue targets = js_intersection_observer_targets(ctx, observer);
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, JS_GetPropertyStr(ctx, targets, "length"));
    if (!len) return false;
    GCValue states = JS_GetPropertyStr(ctx, observer, "__io_state");
    if (!JS_IsArray(ctx, states)) {
        states = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, observer, "__io_state", states);
    }
    GCValue entries = JS_NewArray(ctx);
    uint32_t n = 0;
    for (uint32_t i = 0; i < len; i++) {
        GCValue target = JS_GetPropertyUint32(ctx, targets, i);
        int st = -1;
        GCValue prev = JS_GetPropertyUint32(ctx, states, i);
        int32_t pst = -2;   /* never reported */
        if (JS_IsNumber(prev)) JS_ToInt32(ctx, &pst, prev);
        GCValue entry = io_compute(ctx, observer, target, &st, pst);
        if (pst == st) continue;
        JS_SetPropertyUint32(ctx, states, i, JS_NewInt32(ctx, st));
        JS_SetPropertyUint32(ctx, entries, n++, entry);
    }
    if (!n) return false;
    GCValue args[2] = { entries, observer };
    GCValue r = JS_Call(ctx, cb, JS_UNDEFINED, 2, args);
    if (JS_IsException(r)) JS_GetException(ctx);
    return true;
}

/* Targets observe() added since the last update: reported at the next
 * rendering opportunity, not after the 100 ms the tick waits otherwise. */
static bool g_io_pending;

/* Observers with targets, for the per-frame update. */
static GCValue io_registry(JSContextHandle ctx) {
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue reg = JS_GetPropertyStr(ctx, global, "__cyber_io_observers");
    if (!JS_IsArray(ctx, reg)) {
        reg = JS_NewArray(ctx);
        JSAtom a = JS_NewAtom(ctx, "__cyber_io_observers");
        JS_DefinePropertyValue(ctx, global, a, reg, JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
        JS_FreeAtom(ctx, a);
    }
    return reg;
}

/* Called from the event loop: re-evaluate every observer (at most every
 * 100 ms, or at once when observe() added targets), as a browser does each
 * rendering opportunity ("update intersection observations"), so targets
 * that become visible (or stop being visible) after a layout change are
 * told; all observers against one layout.  Returns the callbacks it ran. */
int intersection_observers_tick(JSContextHandle ctx) {
    CP_ACC("IntersectionObserver tick");
    static unsigned long long last;
    static uint64_t last_dv, last_sv;
    extern uint64_t g_dom_scroll_version;
    unsigned long long now = (unsigned long long)page_clock_now_ms();
    /* (a frame after the tree or a scroll offset changed, else every 100 ms) */
    bool moved = g_dom.dirty_version != last_dv || g_dom_scroll_version != last_sv;
    if (!g_io_pending && !(moved && now - last >= 16) && now - last < 100) return 0;
    /* (a browser's tab, in real time: after a frame was built since the last
     * look, or a target newly observed; each look lays the page out, and a
     * page loading changes it every turn) */
    {
        extern bool g_io_per_frame;
        extern uint64_t g_frame_layouts;
        extern bool page_clock_virtual(void);
        static uint64_t frames_seen;
        if (g_io_per_frame && !page_clock_virtual() && !g_io_pending && g_frame_layouts == frames_seen) return 0;
        /* (and no oftener than every 100 ms while the page changes each frame:
         * each look forces a layout of its own beside the frame's, which an
         * animation driven by script, as github.com's intro, paid every frame;
         * what observers do with it (load, reveal) waits at most that long) */
        if (g_io_per_frame && !page_clock_virtual() && !g_io_pending && now - last < 100) return 0;
        frames_seen = g_frame_layouts;
    }
    g_io_pending = false;
    last = now;
    last_dv = g_dom.dirty_version;
    last_sv = g_dom_scroll_version;
    GCValue global = JS_GetGlobalObject(ctx);
    GCValue reg = JS_GetPropertyStr(ctx, global, "__cyber_io_observers");
    if (!JS_IsArray(ctx, reg)) return 0;
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, JS_GetPropertyStr(ctx, reg, "length"));
    int ran = 0;
    for (uint32_t i = 0; i < len; i++) ran += io_update(ctx, JS_GetPropertyUint32(ctx, reg, i));
    return ran;
}

// IntersectionObserver.prototype.observe(target)
GCValue js_intersection_observer_observe(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (argc < 1) return JS_UNDEFINED;
    GCValue target = argv[0];
    IntersectionObserverDataHandle io = JS_GetOpaqueHandle2(ctx, this_val, js_intersection_observer_class_id);
    if (SAFE_IS_NULL(io)) return JS_UNDEFINED;
    GCValue cb = SAFE_GET_OR(io, IntersectionObserverDataHandle, callback, JS_NULL);
    if (!JS_IsFunction(ctx, cb)) return JS_UNDEFINED;

    GCValue targets = js_intersection_observer_targets(ctx, this_val);
    if (!js_observer_targets_contains(ctx, targets, target)) {
        GCValue len_val = JS_GetPropertyStr(ctx, targets, "length");
        uint32_t len = 0;
        JS_ToUint32(ctx, &len, len_val);
        JS_SetPropertyUint32(ctx, targets, len, target);
    }
    GCValue reg = io_registry(ctx);
    if (!js_observer_targets_contains(ctx, reg, this_val)) {
        uint32_t rl = 0;
        JS_ToUint32(ctx, &rl, JS_GetPropertyStr(ctx, reg, "length"));
        JS_SetPropertyUint32(ctx, reg, rl, this_val);
    }
    g_io_pending = true;
    return JS_UNDEFINED;
}

/* Remove item `i` of a JS array (shift down). */
static void io_array_remove(JSContextHandle ctx, GCValue arr, uint32_t i) {
    if (!JS_IsArray(ctx, arr)) return;
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, JS_GetPropertyStr(ctx, arr, "length"));
    if (i >= len) return;
    for (uint32_t j = i; j + 1 < len; j++)
        JS_SetPropertyUint32(ctx, arr, j, JS_GetPropertyUint32(ctx, arr, j + 1));
    JS_SetPropertyStr(ctx, arr, "length", JS_NewInt32(ctx, (int32_t)(len - 1)));
}

// IntersectionObserver.prototype.unobserve(target)
GCValue js_intersection_observer_unobserve(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (argc < 1) return JS_UNDEFINED;
    GCValue target = argv[0];
    GCValue targets = JS_GetPropertyStr(ctx, this_val, "__io_targets");
    if (!JS_IsArray(ctx, targets)) return JS_UNDEFINED;
    GCValue len_val = JS_GetPropertyStr(ctx, targets, "length");
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, len_val);
    for (int i = (int)len - 1; i >= 0; i--) {
        GCValue item = JS_GetPropertyUint32(ctx, targets, (uint32_t)i);
        if (JS_StrictEq(ctx, item, target)) {
            io_array_remove(ctx, targets, (uint32_t)i);
            io_array_remove(ctx, JS_GetPropertyStr(ctx, this_val, "__io_state"), (uint32_t)i);
            break;
        }
    }
    return JS_UNDEFINED;
}

// IntersectionObserver.prototype.disconnect()
GCValue js_intersection_observer_disconnect(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    JS_SetPropertyStr(ctx, this_val, "__io_targets", JS_NewArray(ctx));
    JS_SetPropertyStr(ctx, this_val, "__io_state", JS_NewArray(ctx));
    GCValue reg = io_registry(ctx);
    uint32_t rl = 0;
    JS_ToUint32(ctx, &rl, JS_GetPropertyStr(ctx, reg, "length"));
    for (uint32_t i = 0; i < rl; i++) {
        if (JS_StrictEq(ctx, JS_GetPropertyUint32(ctx, reg, i), this_val)) { io_array_remove(ctx, reg, i); break; }
    }
    return JS_UNDEFINED;
}

// IntersectionObserver.prototype.takeRecords()
GCValue js_intersection_observer_takeRecords(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    return JS_NewArray(ctx);
}

const JSCFunctionListEntry js_intersection_observer_proto_funcs[] = {
    JS_CFUNC_DEF("observe", 1, js_intersection_observer_observe),
    JS_CFUNC_DEF("unobserve", 1, js_intersection_observer_unobserve),
    JS_CFUNC_DEF("disconnect", 0, js_intersection_observer_disconnect),
    JS_CFUNC_DEF("takeRecords", 0, js_intersection_observer_takeRecords),
};
const size_t js_intersection_observer_proto_funcs_count = sizeof(js_intersection_observer_proto_funcs) / sizeof(js_intersection_observer_proto_funcs[0]);

// ============================================================================
// Performance API Implementation
// ============================================================================

// PerformanceData, PerformanceEntryData, PerformanceObserverData structs are defined in browser_api_impl_types.h

void js_performance_finalizer(JSRuntimeHandle rt, GCValue val) {
    // PerformanceData memory is managed by GC, no manual cleanup needed
    (void)rt;
    (void)val;
}

void js_performance_entry_finalizer(JSRuntimeHandle rt, GCValue val) {
    // PerformanceEntryData memory is managed by GC, no manual cleanup needed
    (void)rt;
    (void)val;
}

void js_performance_observer_finalizer(JSRuntimeHandle rt, GCValue val) {
    // PerformanceObserverData memory is managed by GC, no manual cleanup needed
    (void)rt;
    (void)val;
}

void js_performance_observer_mark(JSRuntimeHandle rt, GCValue val, JS_MarkFunc *mark_func) {
    GCHandle po_handle = JS_GetOpaqueHandle(val, js_performance_observer_class_id);
    if (po_handle == GC_HANDLE_NULL) return;
    mark_func(rt, po_handle);
    PerformanceObserverData *po = (PerformanceObserverData *)gc_deref(po_handle);
    if (!po) return;
    JS_MarkValue(rt, po->callback, mark_func);
}

JSClassDef js_performance_class_def = {
    .class_name = "Performance",
    .finalizer = js_performance_finalizer,
};

JSClassDef js_performance_entry_class_def = {
    .class_name = "PerformanceEntry",
    .finalizer = js_performance_entry_finalizer,
};

JSClassDef js_performance_observer_class_def = {
    .class_name = "PerformanceObserver",
    .finalizer = js_performance_observer_finalizer,
    .gc_mark   = js_performance_observer_mark,
};

// Performance.now() - high resolution timestamp
double g_performance_time_origin = 0.0;
/* (the page clock's epoch ms less its high-resolution ms, when the origin was set: timeOrigin is the origin in
 * ms since 1970, as timeOrigin + now() is Date.now() (High Resolution Time); resource entries' times, epoch ms,
 * came out as ~1.8e12 past the origin) */
double g_performance_epoch_delta = 0.0;
/* The page's time origin set to when its navigation began (qpc_ms, this machine's performance counter in ms, as
 * performance_get_time_ms reads it): the UI's request for it, or the process's start -- it was the engine's first setup,
 * so a page in a spare or reused process counted from long before its navigation, and a new process's ~60 ms start
 * was not counted at all.  Not on a deterministic or virtual clock. */
extern bool det_clock_on(void);
extern bool page_clock_virtual(void);
void performance_set_time_origin(double qpc_ms) {
    if (det_clock_on() || page_clock_virtual() || !(qpc_ms > 0.0)) return;
    double now = performance_get_time_ms();
    if (qpc_ms > now) qpc_ms = now;
    g_performance_time_origin = qpc_ms;
    g_performance_epoch_delta = page_clock_epoch_ms() - now;
}

/* The page clock at high resolution; CYBER_DET_TIME: deterministic
 * (det_clock.h). */
#ifdef _MSC_VER
double performance_get_time_ms(void) {
    if (det_clock_on() || page_clock_virtual()) return page_clock_ms();
    LARGE_INTEGER freq, count;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&count);
    return (double)count.QuadPart * 1000.0 / (double)freq.QuadPart;
}
#else
double performance_get_time_ms(void) {
    if (det_clock_on() || page_clock_virtual()) return page_clock_ms();
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}
#endif

GCValue js_performance_now(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    // Return high resolution timestamp relative to time origin
    double now = performance_get_time_ms() + (double)JS_time_offset_ms - g_performance_time_origin;
    /* (coarsened to 5 microseconds, High Resolution Time; Event.timeStamp is too) */
    return JS_NewFloat64(ctx, floor(now * 200.0) / 200.0);
}

// Performance.timeOrigin getter
GCValue js_performance_get_time_origin(JSContextHandle ctx, GCValue this_val) {
    (void)this_val;
    /* (coarsened as now() is) */
    return JS_NewFloat64(ctx, floor((g_performance_time_origin + g_performance_epoch_delta) * 200.0) / 200.0);
}

// Helper to get PerformanceData from JS object
static PerformanceData* get_performance_data(JSContextHandle ctx, GCValue obj) {
    (void)ctx;
    // Use gc_deref to get pointer from handle stored in opaque
    GCHandle handle = JS_GetOpaqueHandle(obj, JS_GC_OBJ_TYPE_DATA);
    if (handle == GC_HANDLE_NULL) return NULL;
    return (PerformanceData*)gc_deref(handle);
}

// Performance.getEntries()
GCValue js_performance_get_entries(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    GCValue result = JS_NewArray(ctx);
    
    PerformanceData* perf = get_performance_data(ctx, this_val);
    if (!perf) return result;
    
    for (int i = 0; i < perf->entry_count; i++) {
        // Create PerformanceEntry object
        GCValue entry = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, entry, "name", JS_NewString(ctx, perf->entries[i].name));
        JS_SetPropertyStr(ctx, entry, "entryType", JS_NewString(ctx, perf->entries[i].entryType));
        JS_SetPropertyStr(ctx, entry, "startTime", JS_NewFloat64(ctx, perf->entries[i].startTime));
        JS_SetPropertyStr(ctx, entry, "duration", JS_NewFloat64(ctx, perf->entries[i].duration));
        JS_SetPropertyUint32(ctx, result, i, entry);
    }
    
    return result;
}

// Performance.getEntriesByType(type)
GCValue js_performance_get_entries_by_type(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    GCValue result = JS_NewArray(ctx);
    
    if (argc < 1) return result;
    
    const char *type = JS_ToCString(ctx, argv[0]);
    if (!type) return result;
    
    PerformanceData* perf = get_performance_data(ctx, this_val);
    if (!perf) return result;
    
    int idx = 0;
    for (int i = 0; i < perf->entry_count; i++) {
        if (strcmp(perf->entries[i].entryType, type) == 0) {
            GCValue entry = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, entry, "name", JS_NewString(ctx, perf->entries[i].name));
            JS_SetPropertyStr(ctx, entry, "entryType", JS_NewString(ctx, perf->entries[i].entryType));
            JS_SetPropertyStr(ctx, entry, "startTime", JS_NewFloat64(ctx, perf->entries[i].startTime));
            JS_SetPropertyStr(ctx, entry, "duration", JS_NewFloat64(ctx, perf->entries[i].duration));
            JS_SetPropertyUint32(ctx, result, idx++, entry);
        }
    }
    
    return result;
}

// Performance.getEntriesByName(name, type)
GCValue js_performance_get_entries_by_name(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    GCValue result = JS_NewArray(ctx);
    
    if (argc < 1) return result;
    
    const char *name = JS_ToCString(ctx, argv[0]);
    if (!name) return result;
    
    // Optional type filter
    const char *type_filter = NULL;
    if (argc >= 2) {
        type_filter = JS_ToCString(ctx, argv[1]);
    }
    
    PerformanceData* perf = get_performance_data(ctx, this_val);
    if (!perf) return result;
    
    int idx = 0;
    for (int i = 0; i < perf->entry_count; i++) {
        if (strcmp(perf->entries[i].name, name) == 0) {
            // Check type filter if provided
            if (type_filter && strcmp(perf->entries[i].entryType, type_filter) != 0) {
                continue;
            }
            GCValue entry = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, entry, "name", JS_NewString(ctx, perf->entries[i].name));
            JS_SetPropertyStr(ctx, entry, "entryType", JS_NewString(ctx, perf->entries[i].entryType));
            JS_SetPropertyStr(ctx, entry, "startTime", JS_NewFloat64(ctx, perf->entries[i].startTime));
            JS_SetPropertyStr(ctx, entry, "duration", JS_NewFloat64(ctx, perf->entries[i].duration));
            JS_SetPropertyUint32(ctx, result, idx++, entry);
        }
    }
    
    return result;
}

// Performance.mark(name)
GCValue js_performance_mark(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (argc < 1) return JS_UNDEFINED;
    
    const char *name = JS_ToCString(ctx, argv[0]);
    if (!name) return JS_UNDEFINED;
    
    PerformanceData* perf = get_performance_data(ctx, this_val);
    if (!perf) return JS_UNDEFINED;
    
    if (perf->entry_count >= PERFORMANCE_MAX_ENTRIES) {
        platform_log(LOG_LEVEL_ERROR, "Performance", "FATAL: Performance entry limit of %d exceeded. Aborting.", PERFORMANCE_MAX_ENTRIES);
        abort();
    }
    
    // Add mark entry
    PerformanceEntryData* entry = &perf->entries[perf->entry_count++];
    strncpy(entry->name, name, sizeof(entry->name) - 1);
    strncpy(entry->entryType, "mark", sizeof(entry->entryType) - 1);
    entry->startTime = performance_get_time_ms() + (double)JS_time_offset_ms - g_performance_time_origin;
    entry->duration = 0;
    
    return JS_UNDEFINED;
}

// Performance.measure(name, startMark, endMark)
GCValue js_performance_measure(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (argc < 1) return JS_UNDEFINED;
    
    const char *name = JS_ToCString(ctx, argv[0]);
    if (!name) return JS_UNDEFINED;
    
    PerformanceData* perf = get_performance_data(ctx, this_val);
    if (!perf) return JS_UNDEFINED;
    
    if (perf->entry_count >= PERFORMANCE_MAX_ENTRIES) {
        platform_log(LOG_LEVEL_ERROR, "Performance", "FATAL: Performance entry limit of %d exceeded. Aborting.", PERFORMANCE_MAX_ENTRIES);
        abort();
    }
    
    double start_time = 0;
    double end_time = performance_get_time_ms() + (double)JS_time_offset_ms - g_performance_time_origin;
    
    // Parse startMark if provided
    if (argc >= 2 && JS_IsString(argv[1])) {
        const char *start_mark = JS_ToCString(ctx, argv[1]);
        if (start_mark) {
            // Find the mark
            for (int i = 0; i < perf->entry_count; i++) {
                if (strcmp(perf->entries[i].name, start_mark) == 0 && 
                    strcmp(perf->entries[i].entryType, "mark") == 0) {
                    start_time = perf->entries[i].startTime;
                    break;
                }
            }
        }
    }
    
    // Parse endMark if provided
    if (argc >= 3 && JS_IsString(argv[2])) {
        const char *end_mark = JS_ToCString(ctx, argv[2]);
        if (end_mark) {
            // Find the mark
            for (int i = 0; i < perf->entry_count; i++) {
                if (strcmp(perf->entries[i].name, end_mark) == 0 && 
                    strcmp(perf->entries[i].entryType, "mark") == 0) {
                    end_time = perf->entries[i].startTime;
                    break;
                }
            }
        }
    }
    
    // Add measure entry
    PerformanceEntryData* entry = &perf->entries[perf->entry_count++];
    strncpy(entry->name, name, sizeof(entry->name) - 1);
    strncpy(entry->entryType, "measure", sizeof(entry->entryType) - 1);
    entry->startTime = start_time;
    entry->duration = end_time - start_time;
    
    return JS_UNDEFINED;
}

// Performance.clearMarks(name)
GCValue js_performance_clear_marks(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    PerformanceData* perf = get_performance_data(ctx, this_val);
    if (!perf) return JS_UNDEFINED;
    
    const char *name_filter = NULL;
    if (argc >= 1 && JS_IsString(argv[0])) {
        name_filter = JS_ToCString(ctx, argv[0]);
    }
    
    int write_idx = 0;
    for (int i = 0; i < perf->entry_count; i++) {
        int should_remove = (strcmp(perf->entries[i].entryType, "mark") == 0);
        if (should_remove && name_filter) {
            should_remove = (strcmp(perf->entries[i].name, name_filter) == 0);
        }
        
        if (!should_remove) {
            // Keep this entry
            if (write_idx != i) {
                perf->entries[write_idx] = perf->entries[i];
            }
            write_idx++;
        }
    }
    perf->entry_count = write_idx;
    
    return JS_UNDEFINED;
}

// Performance.clearMeasures(name)
GCValue js_performance_clear_measures(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    PerformanceData* perf = get_performance_data(ctx, this_val);
    if (!perf) return JS_UNDEFINED;
    
    const char *name_filter = NULL;
    if (argc >= 1 && JS_IsString(argv[0])) {
        name_filter = JS_ToCString(ctx, argv[0]);
    }
    
    int write_idx = 0;
    for (int i = 0; i < perf->entry_count; i++) {
        int should_remove = (strcmp(perf->entries[i].entryType, "measure") == 0);
        if (should_remove && name_filter) {
            should_remove = (strcmp(perf->entries[i].name, name_filter) == 0);
        }
        
        if (!should_remove) {
            // Keep this entry
            if (write_idx != i) {
                perf->entries[write_idx] = perf->entries[i];
            }
            write_idx++;
        }
    }
    perf->entry_count = write_idx;
    
    return JS_UNDEFINED;
}

// Performance.clearResourceTimings()
GCValue js_performance_clear_resource_timings(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    PerformanceData* perf = get_performance_data(ctx, this_val);
    if (!perf) return JS_UNDEFINED;
    
    int write_idx = 0;
    for (int i = 0; i < perf->entry_count; i++) {
        int should_remove = (strcmp(perf->entries[i].entryType, "resource") == 0);
        
        if (!should_remove) {
            // Keep this entry
            if (write_idx != i) {
                perf->entries[write_idx] = perf->entries[i];
            }
            write_idx++;
        }
    }
    perf->entry_count = write_idx;
    
    return JS_UNDEFINED;
}

// PerformanceTimingData struct is defined in browser_api_impl_types.h

void js_performance_timing_finalizer(JSRuntimeHandle rt, GCValue val) {
    // PerformanceTimingData memory is managed by GC, no manual cleanup needed
    (void)rt;
    (void)val;
}

JSClassDef js_performance_timing_class_def = {
    .class_name = "PerformanceTiming",
    .finalizer = js_performance_timing_finalizer,
};

#define DEF_TIMING_GETTER(field) \
static GCValue js_performance_timing_get_##field(JSContextHandle ctx, GCValue this_val) { \
    PerformanceTimingDataHandle timing = JS_GetOpaqueHandle2(ctx, this_val, js_performance_timing_class_id); \
    if (SAFE_IS_NULL(timing)) return JS_ThrowTypeError(ctx, "Invalid PerformanceTiming"); \
    return JS_NewFloat64(ctx, SAFE_GET_OR(timing, PerformanceTimingDataHandle, field, 0.0)); \
}

DEF_TIMING_GETTER(navigationStart)
DEF_TIMING_GETTER(unloadEventStart)
DEF_TIMING_GETTER(unloadEventEnd)
DEF_TIMING_GETTER(redirectStart)
DEF_TIMING_GETTER(redirectEnd)
DEF_TIMING_GETTER(fetchStart)
DEF_TIMING_GETTER(domainLookupStart)
DEF_TIMING_GETTER(domainLookupEnd)
DEF_TIMING_GETTER(connectStart)
DEF_TIMING_GETTER(connectEnd)
DEF_TIMING_GETTER(secureConnectionStart)
DEF_TIMING_GETTER(requestStart)
DEF_TIMING_GETTER(responseStart)
DEF_TIMING_GETTER(responseEnd)
DEF_TIMING_GETTER(domLoading)
DEF_TIMING_GETTER(domInteractive)
DEF_TIMING_GETTER(domContentLoadedEventStart)
DEF_TIMING_GETTER(domContentLoadedEventEnd)
DEF_TIMING_GETTER(domComplete)
DEF_TIMING_GETTER(loadEventStart)
DEF_TIMING_GETTER(loadEventEnd)

#undef DEF_TIMING_GETTER

const JSCFunctionListEntry js_performance_timing_proto_funcs[] = {
    JS_CGETSET_DEF("navigationStart", js_performance_timing_get_navigationStart, NULL),
    JS_CGETSET_DEF("unloadEventStart", js_performance_timing_get_unloadEventStart, NULL),
    JS_CGETSET_DEF("unloadEventEnd", js_performance_timing_get_unloadEventEnd, NULL),
    JS_CGETSET_DEF("redirectStart", js_performance_timing_get_redirectStart, NULL),
    JS_CGETSET_DEF("redirectEnd", js_performance_timing_get_redirectEnd, NULL),
    JS_CGETSET_DEF("fetchStart", js_performance_timing_get_fetchStart, NULL),
    JS_CGETSET_DEF("domainLookupStart", js_performance_timing_get_domainLookupStart, NULL),
    JS_CGETSET_DEF("domainLookupEnd", js_performance_timing_get_domainLookupEnd, NULL),
    JS_CGETSET_DEF("connectStart", js_performance_timing_get_connectStart, NULL),
    JS_CGETSET_DEF("connectEnd", js_performance_timing_get_connectEnd, NULL),
    JS_CGETSET_DEF("secureConnectionStart", js_performance_timing_get_secureConnectionStart, NULL),
    JS_CGETSET_DEF("requestStart", js_performance_timing_get_requestStart, NULL),
    JS_CGETSET_DEF("responseStart", js_performance_timing_get_responseStart, NULL),
    JS_CGETSET_DEF("responseEnd", js_performance_timing_get_responseEnd, NULL),
    JS_CGETSET_DEF("domLoading", js_performance_timing_get_domLoading, NULL),
    JS_CGETSET_DEF("domInteractive", js_performance_timing_get_domInteractive, NULL),
    JS_CGETSET_DEF("domContentLoadedEventStart", js_performance_timing_get_domContentLoadedEventStart, NULL),
    JS_CGETSET_DEF("domContentLoadedEventEnd", js_performance_timing_get_domContentLoadedEventEnd, NULL),
    JS_CGETSET_DEF("domComplete", js_performance_timing_get_domComplete, NULL),
    JS_CGETSET_DEF("loadEventStart", js_performance_timing_get_loadEventStart, NULL),
    JS_CGETSET_DEF("loadEventEnd", js_performance_timing_get_loadEventEnd, NULL),
    JS_CGETSET_DEF("toJSON", js_performance_timing_get_navigationStart, NULL), // stub
};
const size_t js_performance_timing_proto_funcs_count = sizeof(js_performance_timing_proto_funcs) / sizeof(js_performance_timing_proto_funcs[0]);

// Performance.timing getter - returns a simple object with timing properties
GCValue js_performance_get_timing(JSContextHandle ctx, GCValue this_val) {
    // Get the timing object from the Performance instance's opaque data
    // For simplicity, we store the timing object as a property on the performance instance
    GCValue timing_prop = JS_GetPropertyStr(ctx, this_val, "__timing");
    if (!JS_IsUndefined(timing_prop) && !JS_IsNull(timing_prop)) {
        return timing_prop;
    }

    // Create a simple timing object with all properties set to 0
    GCValue timing_obj = JS_NewObject(ctx);
    
    // Set all timing properties to 0
    JS_SetPropertyStr(ctx, timing_obj, "navigationStart", JS_NewFloat64(ctx, 0.0));
    JS_SetPropertyStr(ctx, timing_obj, "unloadEventStart", JS_NewFloat64(ctx, 0.0));
    JS_SetPropertyStr(ctx, timing_obj, "unloadEventEnd", JS_NewFloat64(ctx, 0.0));
    JS_SetPropertyStr(ctx, timing_obj, "redirectStart", JS_NewFloat64(ctx, 0.0));
    JS_SetPropertyStr(ctx, timing_obj, "redirectEnd", JS_NewFloat64(ctx, 0.0));
    JS_SetPropertyStr(ctx, timing_obj, "fetchStart", JS_NewFloat64(ctx, 0.0));
    JS_SetPropertyStr(ctx, timing_obj, "domainLookupStart", JS_NewFloat64(ctx, 0.0));
    JS_SetPropertyStr(ctx, timing_obj, "domainLookupEnd", JS_NewFloat64(ctx, 0.0));
    JS_SetPropertyStr(ctx, timing_obj, "connectStart", JS_NewFloat64(ctx, 0.0));
    JS_SetPropertyStr(ctx, timing_obj, "connectEnd", JS_NewFloat64(ctx, 0.0));
    JS_SetPropertyStr(ctx, timing_obj, "secureConnectionStart", JS_NewFloat64(ctx, 0.0));
    JS_SetPropertyStr(ctx, timing_obj, "requestStart", JS_NewFloat64(ctx, 0.0));
    JS_SetPropertyStr(ctx, timing_obj, "responseStart", JS_NewFloat64(ctx, 0.0));
    JS_SetPropertyStr(ctx, timing_obj, "responseEnd", JS_NewFloat64(ctx, 0.0));
    JS_SetPropertyStr(ctx, timing_obj, "domLoading", JS_NewFloat64(ctx, 0.0));
    JS_SetPropertyStr(ctx, timing_obj, "domInteractive", JS_NewFloat64(ctx, 0.0));
    JS_SetPropertyStr(ctx, timing_obj, "domContentLoadedEventStart", JS_NewFloat64(ctx, 0.0));
    JS_SetPropertyStr(ctx, timing_obj, "domContentLoadedEventEnd", JS_NewFloat64(ctx, 0.0));
    JS_SetPropertyStr(ctx, timing_obj, "domComplete", JS_NewFloat64(ctx, 0.0));
    JS_SetPropertyStr(ctx, timing_obj, "loadEventStart", JS_NewFloat64(ctx, 0.0));
    JS_SetPropertyStr(ctx, timing_obj, "loadEventEnd", JS_NewFloat64(ctx, 0.0));
    
    // Store on the performance instance
    JS_SetPropertyStr(ctx, this_val, "__timing", timing_obj);
    
    return timing_obj;
}

const JSCFunctionListEntry js_performance_proto_funcs[] = {
    JS_CFUNC_DEF("now", 0, js_performance_now),
    JS_CGETSET_DEF("timeOrigin", js_performance_get_time_origin, NULL),
    // Note: timing is set directly on the instance, not as a getter on the prototype
    JS_CFUNC_DEF("getEntries", 0, js_performance_get_entries),
    JS_CFUNC_DEF("getEntriesByType", 1, js_performance_get_entries_by_type),
    JS_CFUNC_DEF("getEntriesByName", 1, js_performance_get_entries_by_name),
    JS_CFUNC_DEF("mark", 1, js_performance_mark),
    JS_CFUNC_DEF("measure", 1, js_performance_measure),
    JS_CFUNC_DEF("clearMarks", 0, js_performance_clear_marks),
    JS_CFUNC_DEF("clearMeasures", 0, js_performance_clear_measures),
    JS_CFUNC_DEF("clearResourceTimings", 0, js_performance_clear_resource_timings),
};
const size_t js_performance_proto_funcs_count = sizeof(js_performance_proto_funcs) / sizeof(js_performance_proto_funcs[0]);

// PerformanceEntry.name getter
GCValue js_performance_entry_get_name(JSContextHandle ctx, GCValue this_val) {
    PerformanceEntryDataHandle entry = JS_GetOpaqueHandle2(ctx, this_val, js_performance_entry_class_id);
    if (SAFE_IS_NULL(entry)) return JS_ThrowTypeError(ctx, "Invalid PerformanceEntry");
    return JS_NewString(ctx, SAFE_GET_OR(entry, PerformanceEntryDataHandle, name, ""));
}

// PerformanceEntry.entryType getter
GCValue js_performance_entry_get_entry_type(JSContextHandle ctx, GCValue this_val) {
    PerformanceEntryDataHandle entry = JS_GetOpaqueHandle2(ctx, this_val, js_performance_entry_class_id);
    if (SAFE_IS_NULL(entry)) return JS_ThrowTypeError(ctx, "Invalid PerformanceEntry");
    return JS_NewString(ctx, SAFE_GET_OR(entry, PerformanceEntryDataHandle, entryType, ""));
}

// PerformanceEntry.startTime getter
GCValue js_performance_entry_get_start_time(JSContextHandle ctx, GCValue this_val) {
    PerformanceEntryDataHandle entry = JS_GetOpaqueHandle2(ctx, this_val, js_performance_entry_class_id);
    if (SAFE_IS_NULL(entry)) return JS_ThrowTypeError(ctx, "Invalid PerformanceEntry");
    return JS_NewFloat64(ctx, SAFE_GET_OR(entry, PerformanceEntryDataHandle, startTime, 0.0));
}

// PerformanceEntry.duration getter
GCValue js_performance_entry_get_duration(JSContextHandle ctx, GCValue this_val) {
    PerformanceEntryDataHandle entry = JS_GetOpaqueHandle2(ctx, this_val, js_performance_entry_class_id);
    if (SAFE_IS_NULL(entry)) return JS_ThrowTypeError(ctx, "Invalid PerformanceEntry");
    return JS_NewFloat64(ctx, SAFE_GET_OR(entry, PerformanceEntryDataHandle, duration, 0.0));
}

const JSCFunctionListEntry js_performance_entry_proto_funcs[] = {
    JS_CGETSET_DEF("name", js_performance_entry_get_name, NULL),
    JS_CGETSET_DEF("entryType", js_performance_entry_get_entry_type, NULL),
    JS_CGETSET_DEF("startTime", js_performance_entry_get_start_time, NULL),
    JS_CGETSET_DEF("duration", js_performance_entry_get_duration, NULL),
};
const size_t js_performance_entry_proto_funcs_count = sizeof(js_performance_entry_proto_funcs) / sizeof(js_performance_entry_proto_funcs[0]);

// PerformanceObserver constructor
GCValue js_performance_observer_constructor(JSContextHandle ctx, GCValue new_target, int argc, GCValue *argv) {
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
        return JS_ThrowTypeError(ctx, "PerformanceObserver constructor requires a callback function");
    }
    
    PerformanceObserverDataHandle po = performance_observer_create(ctx, argv[0]);
    if (SAFE_IS_NULL(po)) return JS_ThrowTypeError(ctx, "Invalid PerformanceObserver");
    
    GCValue obj = JS_NewObjectClass(ctx, js_performance_observer_class_id);
    JS_SetOpaqueHandle(obj, po);
    return obj;
}

// PerformanceObserver.prototype.observe(options)
GCValue js_performance_observer_observe(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    return JS_UNDEFINED;
}

// PerformanceObserver.prototype.disconnect()
GCValue js_performance_observer_disconnect(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    return JS_UNDEFINED;
}

// PerformanceObserver.prototype.takeRecords()
GCValue js_performance_observer_takeRecords(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    return JS_NewArray(ctx);
}

// PerformanceObserver.supportedEntryTypes getter
GCValue js_performance_observer_get_supported_entry_types(JSContextHandle ctx, GCValue this_val) {
    (void)this_val;
    GCValue array = JS_NewArray(ctx);
    const char *types[] = {
        "element", "event", "first-input", "largest-contentful-paint",
        "layout-shift", "longtask", "mark", "measure", "navigation",
        "paint", "resource", NULL
    };
    for (int i = 0; types[i]; i++) {
        JS_SetPropertyUint32(ctx, array, (uint32_t)i, JS_NewString(ctx, types[i]));
    }
    return array;
}

const JSCFunctionListEntry js_performance_observer_proto_funcs[] = {
    JS_CFUNC_DEF("observe", 1, js_performance_observer_observe),
    JS_CFUNC_DEF("disconnect", 0, js_performance_observer_disconnect),
    JS_CFUNC_DEF("takeRecords", 0, js_performance_observer_takeRecords),
    JS_CGETSET_DEF("supportedEntryTypes", js_performance_observer_get_supported_entry_types, NULL),
};
const size_t js_performance_observer_proto_funcs_count = sizeof(js_performance_observer_proto_funcs) / sizeof(js_performance_observer_proto_funcs[0]);

// ============================================================================
// DOMRect Implementation
// ============================================================================

// DOMRectData struct is defined in browser_api_impl_types.h

void js_dom_rect_finalizer(JSRuntimeHandle rt, GCValue val) {
    // DOMRectData memory is managed by GC, no manual cleanup needed
    (void)rt;
    (void)val;
}

void js_dom_rect_read_only_finalizer(JSRuntimeHandle rt, GCValue val) {
    // DOMRectData memory is managed by GC, no manual cleanup needed
    (void)rt;
    (void)val;
}

JSClassDef js_dom_rect_class_def = {
    .class_name = "DOMRect",
    .finalizer = js_dom_rect_finalizer,
};

JSClassDef js_dom_rect_read_only_class_def = {
    .class_name = "DOMRectReadOnly",
    .finalizer = js_dom_rect_read_only_finalizer,
};

// Element.prototype.getBoundingClientRect - the border box from the cached
// layout (all zeros without a box); the page is never scrolled.
GCValue js_element_getBoundingClientRect(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DOMRectDataHandle rect = dom_rect_create();
    if (SAFE_IS_NULL(rect)) return JS_ThrowTypeError(ctx, "Invalid DOMRect");

    LayoutQueryBox box;
    layout_query_element_box(ctx, this_val, &box);
    SAFE_SET(rect, DOMRectDataHandle, x, box.x);
    SAFE_SET(rect, DOMRectDataHandle, y, box.y);
    SAFE_SET(rect, DOMRectDataHandle, width, box.width);
    SAFE_SET(rect, DOMRectDataHandle, height, box.height);
    dom_rect_compute_bounds(rect);
    
    GCValue obj = JS_NewObjectClass(ctx, js_dom_rect_class_id);
    JS_SetOpaqueHandle(obj, rect);
    return obj;
}

static GCValue js_rect_list_item(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    uint32_t i = 0;
    if (argc < 1 || JS_ToUint32(ctx, &i, argv[0]) < 0) return JS_NULL;
    GCValue v = JS_GetPropertyUint32(ctx, this_val, i);
    return JS_IsUndefined(v) ? JS_NULL : v;
}

// Element.prototype.getClientRects - one rect per line an inline element is
// on, else its border box (none without a box), from the cached layout.
GCValue js_element_getClientRects(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    double r[64][4];
    int n = layout_query_client_rects(ctx, this_val, r, 64);
    GCValue list = JS_NewArray(ctx);
    for (int i = 0; i < n; i++) {
        DOMRectDataHandle rect = dom_rect_create();
        if (SAFE_IS_NULL(rect)) break;
        SAFE_SET(rect, DOMRectDataHandle, x, r[i][0]);
        SAFE_SET(rect, DOMRectDataHandle, y, r[i][1]);
        SAFE_SET(rect, DOMRectDataHandle, width, r[i][2]);
        SAFE_SET(rect, DOMRectDataHandle, height, r[i][3]);
        dom_rect_compute_bounds(rect);
        GCValue obj = JS_NewObjectClass(ctx, js_dom_rect_class_id);
        JS_SetOpaqueHandle(obj, rect);
        JS_SetPropertyUint32(ctx, list, (uint32_t)i, obj);
    }
    JS_SetPropertyStr(ctx, list, "item", JS_NewCFunction(ctx, js_rect_list_item, "item", 1));
    return list;
}

// DOMRect constructor
GCValue js_dom_rect_constructor(JSContextHandle ctx, GCValue new_target, int argc, GCValue *argv) {
    DOMRectDataHandle rect = dom_rect_create();
    if (SAFE_IS_NULL(rect)) return JS_ThrowTypeError(ctx, "Invalid DOMRect");
    
    double x = 0, y = 0, width = 0, height = 0;
    
    if (argc > 0) JS_ToFloat64(ctx, &x, argv[0]);
    if (argc > 1) JS_ToFloat64(ctx, &y, argv[1]);
    if (argc > 2) JS_ToFloat64(ctx, &width, argv[2]);
    if (argc > 3) JS_ToFloat64(ctx, &height, argv[3]);
    
    SAFE_SET(rect, DOMRectDataHandle, x, x);
    SAFE_SET(rect, DOMRectDataHandle, y, y);
    SAFE_SET(rect, DOMRectDataHandle, width, width);
    SAFE_SET(rect, DOMRectDataHandle, height, height);
    dom_rect_compute_bounds(rect);
    
    GCValue obj = JS_NewObjectClass(ctx, js_dom_rect_class_id);
    JS_SetOpaqueHandle(obj, rect);
    return obj;
}

// DOMRectReadOnly constructor
GCValue js_dom_rect_read_only_constructor(JSContextHandle ctx, GCValue new_target, int argc, GCValue *argv) {
    DOMRectDataHandle rect = dom_rect_create();
    if (SAFE_IS_NULL(rect)) return JS_ThrowTypeError(ctx, "Invalid DOMRect");
    
    double x = 0, y = 0, width = 0, height = 0;
    
    if (argc > 0) JS_ToFloat64(ctx, &x, argv[0]);
    if (argc > 1) JS_ToFloat64(ctx, &y, argv[1]);
    if (argc > 2) JS_ToFloat64(ctx, &width, argv[2]);
    if (argc > 3) JS_ToFloat64(ctx, &height, argv[3]);
    
    SAFE_SET(rect, DOMRectDataHandle, x, x);
    SAFE_SET(rect, DOMRectDataHandle, y, y);
    SAFE_SET(rect, DOMRectDataHandle, width, width);
    SAFE_SET(rect, DOMRectDataHandle, height, height);
    dom_rect_compute_bounds(rect);
    
    GCValue obj = JS_NewObjectClass(ctx, js_dom_rect_read_only_class_id);
    JS_SetOpaqueHandle(obj, rect);
    return obj;
}

// DOMRect.fromRect(other)
GCValue js_dom_rect_from_rect(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    double x = 0, y = 0, width = 0, height = 0;
    
    if (argc > 0 && JS_IsObject(argv[0])) {
        GCValue x_val = JS_GetPropertyStr(ctx, argv[0], "x");
        GCValue y_val = JS_GetPropertyStr(ctx, argv[0], "y");
        GCValue w_val = JS_GetPropertyStr(ctx, argv[0], "width");
        GCValue h_val = JS_GetPropertyStr(ctx, argv[0], "height");
        
        JS_ToFloat64(ctx, &x, x_val);
        JS_ToFloat64(ctx, &y, y_val);
        JS_ToFloat64(ctx, &width, w_val);
        JS_ToFloat64(ctx, &height, h_val);




    }
    
    GCValue args[4] = {
        JS_NewFloat64(ctx, x),
        JS_NewFloat64(ctx, y),
        JS_NewFloat64(ctx, width),
        JS_NewFloat64(ctx, height)
    };
    
    GCValue result = js_dom_rect_constructor(ctx, JS_UNDEFINED, 4, args);




    return result;
}

// DOMRectReadOnly.fromRect(other)
GCValue js_dom_rect_read_only_from_rect(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    double x = 0, y = 0, width = 0, height = 0;
    
    if (argc > 0 && JS_IsObject(argv[0])) {
        GCValue x_val = JS_GetPropertyStr(ctx, argv[0], "x");
        GCValue y_val = JS_GetPropertyStr(ctx, argv[0], "y");
        GCValue w_val = JS_GetPropertyStr(ctx, argv[0], "width");
        GCValue h_val = JS_GetPropertyStr(ctx, argv[0], "height");
        
        JS_ToFloat64(ctx, &x, x_val);
        JS_ToFloat64(ctx, &y, y_val);
        JS_ToFloat64(ctx, &width, w_val);
        JS_ToFloat64(ctx, &height, h_val);




    }
    
    GCValue args[4] = {
        JS_NewFloat64(ctx, x),
        JS_NewFloat64(ctx, y),
        JS_NewFloat64(ctx, width),
        JS_NewFloat64(ctx, height)
    };
    
    GCValue result = js_dom_rect_read_only_constructor(ctx, JS_UNDEFINED, 4, args);




    return result;
}

#define DEF_DOM_RECT_GETTER(name, field) \
static GCValue js_dom_rect_get_##name(JSContextHandle ctx, GCValue this_val) { \
    DOMRectDataHandle rect = JS_GetOpaqueHandle(this_val, js_dom_rect_class_id); \
    if (SAFE_IS_NULL(rect)) { \
        rect = JS_GetOpaqueHandle(this_val, js_dom_rect_read_only_class_id); \
        if (SAFE_IS_NULL(rect)) return JS_ThrowTypeError(ctx, "Invalid DOMRect"); \
    } \
    return JS_NewFloat64(ctx, SAFE_GET_OR(rect, DOMRectDataHandle, field, 0.0)); \
}

DEF_DOM_RECT_GETTER(x, x)
DEF_DOM_RECT_GETTER(y, y)
DEF_DOM_RECT_GETTER(width, width)
DEF_DOM_RECT_GETTER(height, height)
#undef DEF_DOM_RECT_GETTER

/* The edges from x, y, width and height as they are now: the lesser and the
 * greater of each pair (a negative size goes the other way); NaN stays NaN. */
static double rect_min(double a, double b) { return isnan(a) || isnan(b) ? NAN : a < b ? a : b; }
static double rect_max(double a, double b) { return isnan(a) || isnan(b) ? NAN : a > b ? a : b; }
#define DEF_DOM_RECT_EDGE(name, expr) \
static GCValue js_dom_rect_get_##name(JSContextHandle ctx, GCValue this_val) { \
    DOMRectDataHandle rect = JS_GetOpaqueHandle(this_val, js_dom_rect_class_id); \
    if (SAFE_IS_NULL(rect)) { \
        rect = JS_GetOpaqueHandle(this_val, js_dom_rect_read_only_class_id); \
        if (SAFE_IS_NULL(rect)) return JS_ThrowTypeError(ctx, "Invalid DOMRect"); \
    } \
    double x = SAFE_GET_OR(rect, DOMRectDataHandle, x, 0.0), y = SAFE_GET_OR(rect, DOMRectDataHandle, y, 0.0); \
    double w = SAFE_GET_OR(rect, DOMRectDataHandle, width, 0.0), h = SAFE_GET_OR(rect, DOMRectDataHandle, height, 0.0); \
    (void)x; (void)y; (void)w; (void)h; \
    return JS_NewFloat64(ctx, expr); \
}
DEF_DOM_RECT_EDGE(top, rect_min(y, y + h))
DEF_DOM_RECT_EDGE(right, rect_max(x, x + w))
DEF_DOM_RECT_EDGE(bottom, rect_max(y, y + h))
DEF_DOM_RECT_EDGE(left, rect_min(x, x + w))
#undef DEF_DOM_RECT_EDGE

#define DEF_DOM_RECT_SETTER(name, field) \
static GCValue js_dom_rect_set_##name(JSContextHandle ctx, GCValue this_val, GCValue val) { \
    DOMRectDataHandle rect = JS_GetOpaqueHandle(this_val, js_dom_rect_class_id); \
    if (SAFE_IS_NULL(rect)) return JS_ThrowTypeError(ctx, "Invalid DOMRect"); \
    double value; \
    JS_ToFloat64(ctx, &value, val); \
    SAFE_SET(rect, DOMRectDataHandle, field, value); \
    dom_rect_compute_bounds(rect); \
    return JS_UNDEFINED; \
}

DEF_DOM_RECT_SETTER(x, x)
DEF_DOM_RECT_SETTER(y, y)
DEF_DOM_RECT_SETTER(width, width)
DEF_DOM_RECT_SETTER(height, height)

#undef DEF_DOM_RECT_SETTER

/* DOMRectReadOnly.toJSON (Geometry 2): the eight values as an object. */
static GCValue js_dom_rect_to_json(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    static const char *const keys[] = { "x", "y", "width", "height", "top", "right", "bottom", "left" };
    GCValue o = JS_NewObject(ctx);
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
        JS_SetPropertyStr(ctx, o, keys[i], JS_GetPropertyStr(ctx, this_val, keys[i]));
    return o;
}

const JSCFunctionListEntry js_dom_rect_proto_funcs[] = {
    JS_CGETSET_DEF("x", js_dom_rect_get_x, js_dom_rect_set_x),
    JS_CGETSET_DEF("y", js_dom_rect_get_y, js_dom_rect_set_y),
    JS_CGETSET_DEF("width", js_dom_rect_get_width, js_dom_rect_set_width),
    JS_CGETSET_DEF("height", js_dom_rect_get_height, js_dom_rect_set_height),
    JS_CGETSET_DEF("top", js_dom_rect_get_top, NULL),
    JS_CGETSET_DEF("right", js_dom_rect_get_right, NULL),
    JS_CGETSET_DEF("bottom", js_dom_rect_get_bottom, NULL),
    JS_CGETSET_DEF("left", js_dom_rect_get_left, NULL),
    JS_CFUNC_DEF("toJSON", 0, js_dom_rect_to_json),
};
const size_t js_dom_rect_proto_funcs_count = sizeof(js_dom_rect_proto_funcs) / sizeof(js_dom_rect_proto_funcs[0]);

const JSCFunctionListEntry js_dom_rect_read_only_proto_funcs[] = {
    JS_CGETSET_DEF("x", js_dom_rect_get_x, NULL),
    JS_CGETSET_DEF("y", js_dom_rect_get_y, NULL),
    JS_CGETSET_DEF("width", js_dom_rect_get_width, NULL),
    JS_CGETSET_DEF("height", js_dom_rect_get_height, NULL),
    JS_CGETSET_DEF("top", js_dom_rect_get_top, NULL),
    JS_CGETSET_DEF("right", js_dom_rect_get_right, NULL),
    JS_CGETSET_DEF("bottom", js_dom_rect_get_bottom, NULL),
    JS_CGETSET_DEF("left", js_dom_rect_get_left, NULL),
    JS_CFUNC_DEF("toJSON", 0, js_dom_rect_to_json),
};
const size_t js_dom_rect_read_only_proto_funcs_count = sizeof(js_dom_rect_read_only_proto_funcs) / sizeof(js_dom_rect_read_only_proto_funcs[0]);

// ============================================================================
// Date API Implementation
// ============================================================================

void js_date_finalizer(JSRuntimeHandle rt, GCValue val) {
    // DateData memory is managed by GC, no manual cleanup needed
    (void)rt;
    (void)val;
}

JSClassDef js_date_class_def = {
    .class_name = "Date",
    .finalizer = js_date_finalizer,
};

// Helper: Get current time in milliseconds using platform API
long long date_get_current_time_ms(void) {
    return (long long)page_clock_now_ms();
}

// Helper: Parse ISO date string to timestamp (simplified)
long long date_parse_iso_string(const char *str) {
    struct tm tm = {0};
    int ms = 0;
    int tz_offset = 0;
    
    // Try ISO 8601 format: YYYY-MM-DDTHH:MM:SS.sssZ or YYYY-MM-DDTHH:MM:SS.sss+HH:MM
    if (sscanf(str, "%d-%d-%dT%d:%d:%d.%dZ", &tm.tm_year, &tm.tm_mon, &tm.tm_mday,
               &tm.tm_hour, &tm.tm_min, &tm.tm_sec, &ms) >= 6) {
        tm.tm_year -= 1900;
        tm.tm_mon -= 1;
        time_t t = timegm(&tm);
        if (t != -1) return (long long)t * 1000 + ms;
    }
    
    // Try without milliseconds: YYYY-MM-DDTHH:MM:SSZ
    if (sscanf(str, "%d-%d-%dT%d:%d:%dZ", &tm.tm_year, &tm.tm_mon, &tm.tm_mday,
               &tm.tm_hour, &tm.tm_min, &tm.tm_sec) >= 6) {
        tm.tm_year -= 1900;
        tm.tm_mon -= 1;
        time_t t = timegm(&tm);
        if (t != -1) return (long long)t * 1000;
    }
    
    // Try simple date format: YYYY-MM-DD
    if (sscanf(str, "%d-%d-%d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday) >= 3) {
        tm.tm_year -= 1900;
        tm.tm_mon -= 1;
        tm.tm_hour = 0;
        tm.tm_min = 0;
        tm.tm_sec = 0;
        time_t t = timegm(&tm);
        if (t != -1) return (long long)t * 1000;
    }
    
    return 0; // Invalid date
}

// Helper: Convert timestamp to broken-down time
void date_to_utc_time(long long timestamp_ms, struct tm *out_tm, int *out_ms) {
    time_t seconds = (time_t)(timestamp_ms / 1000);
    *out_ms = (int)(timestamp_ms % 1000);
    if (*out_ms < 0) {
        *out_ms += 1000;
        seconds -= 1;
    }
    gmtime_r(&seconds, out_tm);
}

// Helper: Convert timestamp to local time
void date_to_local_time(long long timestamp_ms, struct tm *out_tm, int *out_ms) {
    time_t seconds = (time_t)(timestamp_ms / 1000);
    *out_ms = (int)(timestamp_ms % 1000);
    if (*out_ms < 0) {
        *out_ms += 1000;
        seconds -= 1;
    }
    localtime_r(&seconds, out_tm);
}

// Date constructor
GCValue js_date_constructor(JSContextHandle ctx, GCValue new_target, int argc, GCValue *argv) {
    DateDataHandle date = date_data_create();
    if (SAFE_IS_NULL(date)) return JS_ThrowTypeError(ctx, "Invalid Date");
    
    long long timestamp_ms = 0;
    int is_valid = 1;
    
    if (argc == 0) {
        // new Date() - current time
        timestamp_ms = date_get_current_time_ms();
    } else if (argc == 1) {
        // new Date(value) - value can be string or number
        if (JS_IsString(argv[0])) {
            const char *str = JS_ToCString(ctx, argv[0]);
            if (str) {
                timestamp_ms = date_parse_iso_string(str);
            }
        } else if (JS_IsNumber(argv[0])) {
            double val;
            JS_ToFloat64(ctx, &val, argv[0]);
            timestamp_ms = (long long)val;
        } else if (JS_IsObject(argv[0])) {
            // Check if it's another Date object
            DateDataHandle other = JS_GetOpaqueHandle2(ctx, argv[0], js_date_class_id);
            if (!SAFE_IS_NULL(other)) {
                timestamp_ms = SAFE_GET_OR(other, DateDataHandle, timestamp_ms, 0);
                is_valid = SAFE_GET_OR(other, DateDataHandle, is_valid, 0);
            } else {
                is_valid = 0;
            }
        } else {
            is_valid = 0;
        }
    } else {
        // new Date(year, month, day, hours, minutes, seconds, ms)
        double year = 0, month = 0, day = 1, hours = 0, minutes = 0, seconds = 0, ms = 0;
        JS_ToFloat64(ctx, &year, argv[0]);
        JS_ToFloat64(ctx, &month, argv[1]);
        if (argc > 2) JS_ToFloat64(ctx, &day, argv[2]);
        if (argc > 3) JS_ToFloat64(ctx, &hours, argv[3]);
        if (argc > 4) JS_ToFloat64(ctx, &minutes, argv[4]);
        if (argc > 5) JS_ToFloat64(ctx, &seconds, argv[5]);
        if (argc > 6) JS_ToFloat64(ctx, &ms, argv[6]);
        
        // Handle 2-digit years
        if (year >= 0 && year <= 99) {
            year += 1900;
        }
        
        struct tm tm = {0};
        tm.tm_year = (int)year - 1900;
        tm.tm_mon = (int)month;
        tm.tm_mday = (int)day;
        tm.tm_hour = (int)hours;
        tm.tm_min = (int)minutes;
        tm.tm_sec = (int)seconds;
        
        time_t t = timegm(&tm);
        if (t != -1) {
            timestamp_ms = (long long)t * 1000 + (long long)ms;
        } else {
            is_valid = 0;
        }
    }
    
    SAFE_SET(date, DateDataHandle, timestamp_ms, timestamp_ms);
    SAFE_SET(date, DateDataHandle, is_valid, is_valid);
    
    GCValue obj = JS_NewObjectClass(ctx, js_date_class_id);
    JS_SetOpaqueHandle(obj, date);
    return obj;
}

// Date.prototype.getTime()
GCValue js_date_getTime(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DateDataHandle date = JS_GetOpaqueHandle2(ctx, this_val, js_date_class_id);
    if (SAFE_IS_NULL(date)) return JS_ThrowTypeError(ctx, "Invalid Date object");
    if (!SAFE_GET_OR(date, DateDataHandle, is_valid, 0)) return JS_NewFloat64(ctx, NAN);
    return JS_NewFloat64(ctx, (double)SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0));
}

// Date.prototype.valueOf() - same as getTime
GCValue js_date_valueOf(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    return js_date_getTime(ctx, this_val, argc, argv);
}

// Date.prototype.getFullYear()
GCValue js_date_getFullYear(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DateDataHandle date = JS_GetOpaqueHandle2(ctx, this_val, js_date_class_id);
    if (SAFE_IS_NULL(date) || !SAFE_GET_OR(date, DateDataHandle, is_valid, 0)) return JS_NewFloat64(ctx, NAN);
    
    struct tm tm;
    int ms;
    date_to_local_time(SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0), &tm, &ms);
    return JS_NewInt32(ctx, tm.tm_year + 1900);
}

// Date.prototype.getUTCFullYear()
GCValue js_date_getUTCFullYear(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DateDataHandle date = JS_GetOpaqueHandle2(ctx, this_val, js_date_class_id);
    if (SAFE_IS_NULL(date) || !SAFE_GET_OR(date, DateDataHandle, is_valid, 0)) return JS_NewFloat64(ctx, NAN);
    
    struct tm tm;
    int ms;
    date_to_utc_time(SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0), &tm, &ms);
    return JS_NewInt32(ctx, tm.tm_year + 1900);
}

// Date.prototype.getMonth()
GCValue js_date_getMonth(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DateDataHandle date = JS_GetOpaqueHandle2(ctx, this_val, js_date_class_id);
    if (SAFE_IS_NULL(date) || !SAFE_GET_OR(date, DateDataHandle, is_valid, 0)) return JS_NewFloat64(ctx, NAN);
    
    struct tm tm;
    int ms;
    date_to_local_time(SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0), &tm, &ms);
    return JS_NewInt32(ctx, tm.tm_mon);
}

// Date.prototype.getUTCMonth()
GCValue js_date_getUTCMonth(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DateDataHandle date = JS_GetOpaqueHandle2(ctx, this_val, js_date_class_id);
    if (SAFE_IS_NULL(date) || !SAFE_GET_OR(date, DateDataHandle, is_valid, 0)) return JS_NewFloat64(ctx, NAN);
    
    struct tm tm;
    int ms;
    date_to_utc_time(SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0), &tm, &ms);
    return JS_NewInt32(ctx, tm.tm_mon);
}

// Date.prototype.getDate()
GCValue js_date_getDate(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DateDataHandle date = JS_GetOpaqueHandle2(ctx, this_val, js_date_class_id);
    if (SAFE_IS_NULL(date) || !SAFE_GET_OR(date, DateDataHandle, is_valid, 0)) return JS_NewFloat64(ctx, NAN);
    
    struct tm tm;
    int ms;
    date_to_local_time(SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0), &tm, &ms);
    return JS_NewInt32(ctx, tm.tm_mday);
}

// Date.prototype.getUTCDate()
GCValue js_date_getUTCDate(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DateDataHandle date = JS_GetOpaqueHandle2(ctx, this_val, js_date_class_id);
    if (SAFE_IS_NULL(date) || !SAFE_GET_OR(date, DateDataHandle, is_valid, 0)) return JS_NewFloat64(ctx, NAN);
    
    struct tm tm;
    int ms;
    date_to_utc_time(SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0), &tm, &ms);
    return JS_NewInt32(ctx, tm.tm_mday);
}

// Date.prototype.getDay()
GCValue js_date_getDay(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DateDataHandle date = JS_GetOpaqueHandle2(ctx, this_val, js_date_class_id);
    if (SAFE_IS_NULL(date) || !SAFE_GET_OR(date, DateDataHandle, is_valid, 0)) return JS_NewFloat64(ctx, NAN);
    
    struct tm tm;
    int ms;
    date_to_local_time(SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0), &tm, &ms);
    return JS_NewInt32(ctx, tm.tm_wday);
}

// Date.prototype.getUTCDay()
GCValue js_date_getUTCDay(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DateDataHandle date = JS_GetOpaqueHandle2(ctx, this_val, js_date_class_id);
    if (SAFE_IS_NULL(date) || !SAFE_GET_OR(date, DateDataHandle, is_valid, 0)) return JS_NewFloat64(ctx, NAN);
    
    struct tm tm;
    int ms;
    date_to_utc_time(SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0), &tm, &ms);
    return JS_NewInt32(ctx, tm.tm_wday);
}

// Date.prototype.getHours()
GCValue js_date_getHours(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DateDataHandle date = JS_GetOpaqueHandle2(ctx, this_val, js_date_class_id);
    if (SAFE_IS_NULL(date) || !SAFE_GET_OR(date, DateDataHandle, is_valid, 0)) return JS_NewFloat64(ctx, NAN);
    
    struct tm tm;
    int ms;
    date_to_local_time(SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0), &tm, &ms);
    return JS_NewInt32(ctx, tm.tm_hour);
}

// Date.prototype.getUTCHours()
GCValue js_date_getUTCHours(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DateDataHandle date = JS_GetOpaqueHandle2(ctx, this_val, js_date_class_id);
    if (SAFE_IS_NULL(date) || !SAFE_GET_OR(date, DateDataHandle, is_valid, 0)) return JS_NewFloat64(ctx, NAN);
    
    struct tm tm;
    int ms;
    date_to_utc_time(SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0), &tm, &ms);
    return JS_NewInt32(ctx, tm.tm_hour);
}

// Date.prototype.getMinutes()
GCValue js_date_getMinutes(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DateDataHandle date = JS_GetOpaqueHandle2(ctx, this_val, js_date_class_id);
    if (SAFE_IS_NULL(date) || !SAFE_GET_OR(date, DateDataHandle, is_valid, 0)) return JS_NewFloat64(ctx, NAN);
    
    struct tm tm;
    int ms;
    date_to_local_time(SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0), &tm, &ms);
    return JS_NewInt32(ctx, tm.tm_min);
}

// Date.prototype.getUTCMinutes()
GCValue js_date_getUTCMinutes(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DateDataHandle date = JS_GetOpaqueHandle2(ctx, this_val, js_date_class_id);
    if (SAFE_IS_NULL(date) || !SAFE_GET_OR(date, DateDataHandle, is_valid, 0)) return JS_NewFloat64(ctx, NAN);
    
    struct tm tm;
    int ms;
    date_to_utc_time(SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0), &tm, &ms);
    return JS_NewInt32(ctx, tm.tm_min);
}

// Date.prototype.getSeconds()
GCValue js_date_getSeconds(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DateDataHandle date = JS_GetOpaqueHandle2(ctx, this_val, js_date_class_id);
    if (SAFE_IS_NULL(date) || !SAFE_GET_OR(date, DateDataHandle, is_valid, 0)) return JS_NewFloat64(ctx, NAN);
    
    struct tm tm;
    int ms;
    date_to_local_time(SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0), &tm, &ms);
    return JS_NewInt32(ctx, tm.tm_sec);
}

// Date.prototype.getUTCSeconds()
GCValue js_date_getUTCSeconds(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DateDataHandle date = JS_GetOpaqueHandle2(ctx, this_val, js_date_class_id);
    if (SAFE_IS_NULL(date) || !SAFE_GET_OR(date, DateDataHandle, is_valid, 0)) return JS_NewFloat64(ctx, NAN);
    
    struct tm tm;
    int ms;
    date_to_utc_time(SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0), &tm, &ms);
    return JS_NewInt32(ctx, tm.tm_sec);
}

// Date.prototype.getMilliseconds()
GCValue js_date_getMilliseconds(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DateDataHandle date = JS_GetOpaqueHandle2(ctx, this_val, js_date_class_id);
    if (SAFE_IS_NULL(date) || !SAFE_GET_OR(date, DateDataHandle, is_valid, 0)) return JS_NewFloat64(ctx, NAN);
    
    struct tm tm;
    int ms;
    date_to_local_time(SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0), &tm, &ms);
    return JS_NewInt32(ctx, ms);
}

// Date.prototype.getUTCMilliseconds()
GCValue js_date_getUTCMilliseconds(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DateDataHandle date = JS_GetOpaqueHandle2(ctx, this_val, js_date_class_id);
    if (SAFE_IS_NULL(date) || !SAFE_GET_OR(date, DateDataHandle, is_valid, 0)) return JS_NewFloat64(ctx, NAN);
    
    struct tm tm;
    int ms;
    date_to_utc_time(SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0), &tm, &ms);
    return JS_NewInt32(ctx, ms);
}

// Date.prototype.getTimezoneOffset()
GCValue js_date_getTimezoneOffset(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DateDataHandle date = JS_GetOpaqueHandle2(ctx, this_val, js_date_class_id);
    if (SAFE_IS_NULL(date) || !SAFE_GET_OR(date, DateDataHandle, is_valid, 0)) return JS_NewFloat64(ctx, NAN);
    
    struct tm local_tm, utc_tm;
    int ms;
    date_to_local_time(SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0), &local_tm, &ms);
    date_to_utc_time(SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0), &utc_tm, &ms);
    
    time_t local_t = mktime(&local_tm);
    time_t utc_t = timegm(&utc_tm);
    int offset_minutes = (int)((local_t - utc_t) / 60);
    
    return JS_NewInt32(ctx, offset_minutes);
}

// Date.prototype.toString()
GCValue js_date_toString(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DateDataHandle date = JS_GetOpaqueHandle2(ctx, this_val, js_date_class_id);
    if (SAFE_IS_NULL(date) || !SAFE_GET_OR(date, DateDataHandle, is_valid, 0)) return JS_NewString(ctx, "Invalid Date");
    
    struct tm tm;
    int ms;
    date_to_local_time(SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0), &tm, &ms);
    
    const char *days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    const char *months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                            "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    
    char buf[256];
    snprintf(buf, sizeof(buf), "%s %s %02d %04d %02d:%02d:%02d GMT%+.4d",
             days[tm.tm_wday],
             months[tm.tm_mon],
             tm.tm_mday,
             tm.tm_year + 1900,
             tm.tm_hour,
             tm.tm_min,
             tm.tm_sec,
             0); // Simplified timezone offset
    
    return JS_NewString(ctx, buf);
}

// Date.prototype.toDateString()
GCValue js_date_toDateString(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DateDataHandle date = JS_GetOpaqueHandle2(ctx, this_val, js_date_class_id);
    if (SAFE_IS_NULL(date) || !SAFE_GET_OR(date, DateDataHandle, is_valid, 0)) return JS_NewString(ctx, "Invalid Date");
    
    struct tm tm;
    int ms;
    date_to_local_time(SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0), &tm, &ms);
    
    const char *days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    const char *months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                            "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    
    char buf[64];
    snprintf(buf, sizeof(buf), "%s %s %02d %04d",
             days[tm.tm_wday],
             months[tm.tm_mon],
             tm.tm_mday,
             tm.tm_year + 1900);
    
    return JS_NewString(ctx, buf);
}

// Date.prototype.toTimeString()
GCValue js_date_toTimeString(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DateDataHandle date = JS_GetOpaqueHandle2(ctx, this_val, js_date_class_id);
    if (SAFE_IS_NULL(date) || !SAFE_GET_OR(date, DateDataHandle, is_valid, 0)) return JS_NewString(ctx, "Invalid Date");
    
    struct tm tm;
    int ms;
    date_to_local_time(SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0), &tm, &ms);
    
    char buf[64];
    snprintf(buf, sizeof(buf), "%02d:%02d:%02d GMT%+.4d",
             tm.tm_hour,
             tm.tm_min,
             tm.tm_sec,
             0); // Simplified timezone offset
    
    return JS_NewString(ctx, buf);
}

// Date.prototype.toUTCString()
GCValue js_date_toUTCString(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DateDataHandle date = JS_GetOpaqueHandle2(ctx, this_val, js_date_class_id);
    if (SAFE_IS_NULL(date) || !SAFE_GET_OR(date, DateDataHandle, is_valid, 0)) return JS_NewString(ctx, "Invalid Date");
    
    struct tm tm;
    int ms;
    date_to_utc_time(SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0), &tm, &ms);
    
    const char *days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    const char *months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                            "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    
    char buf[64];
    snprintf(buf, sizeof(buf), "%s, %02d %s %04d %02d:%02d:%02d GMT",
             days[tm.tm_wday],
             tm.tm_mday,
             months[tm.tm_mon],
             tm.tm_year + 1900,
             tm.tm_hour,
             tm.tm_min,
             tm.tm_sec);
    
    return JS_NewString(ctx, buf);
}

// Date.prototype.toISOString()
GCValue js_date_toISOString(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    DateDataHandle date = JS_GetOpaqueHandle2(ctx, this_val, js_date_class_id);
    if (SAFE_IS_NULL(date) || !SAFE_GET_OR(date, DateDataHandle, is_valid, 0)) {
        return JS_ThrowRangeError(ctx, "Invalid Date");
    }
    
    struct tm tm;
    int ms;
    date_to_utc_time(SAFE_GET_OR(date, DateDataHandle, timestamp_ms, 0), &tm, &ms);
    
    char buf[64];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
             tm.tm_year + 1900,
             tm.tm_mon + 1,
             tm.tm_mday,
             tm.tm_hour,
             tm.tm_min,
             tm.tm_sec,
             ms);
    
    return JS_NewString(ctx, buf);
}

// Date.prototype.toJSON()
GCValue js_date_toJSON(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    return js_date_toISOString(ctx, this_val, argc, argv);
}

// Date.prototype[Symbol.toPrimitive]
GCValue js_date_toPrimitive(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (argc < 1) return JS_UNDEFINED;
    
    const char *hint = JS_ToCString(ctx, argv[0]);
    if (!hint) return JS_UNDEFINED;
    
    GCValue result = GC_UNDEFINED;
    if (strcmp(hint, "string") == 0 || strcmp(hint, "default") == 0) {
        result = js_date_toString(ctx, this_val, 0, NULL);
    } else {
        result = js_date_valueOf(ctx, this_val, 0, NULL);
    }
    
    return result;
}

// Date.now() - static method
GCValue js_date_now(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    return JS_NewFloat64(ctx, (double)date_get_current_time_ms());
}

// Date.parse() - static method
GCValue js_date_parse(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 1 || !JS_IsString(argv[0])) return JS_NewFloat64(ctx, NAN);
    
    const char *str = JS_ToCString(ctx, argv[0]);
    if (!str) return JS_NewFloat64(ctx, NAN);
    
    long long ts = date_parse_iso_string(str);
    
    return JS_NewFloat64(ctx, (double)ts);
}

// Date.UTC() - static method
GCValue js_date_UTC(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 2) return JS_NewFloat64(ctx, NAN);
    
    double year = 0, month = 0, day = 1, hours = 0, minutes = 0, seconds = 0, ms = 0;
    JS_ToFloat64(ctx, &year, argv[0]);
    JS_ToFloat64(ctx, &month, argv[1]);
    if (argc > 2) JS_ToFloat64(ctx, &day, argv[2]);
    if (argc > 3) JS_ToFloat64(ctx, &hours, argv[3]);
    if (argc > 4) JS_ToFloat64(ctx, &minutes, argv[4]);
    if (argc > 5) JS_ToFloat64(ctx, &seconds, argv[5]);
    if (argc > 6) JS_ToFloat64(ctx, &ms, argv[6]);
    
    // Handle 2-digit years
    if (year >= 0 && year <= 99) {
        year += 1900;
    }
    
    struct tm tm = {0};
    tm.tm_year = (int)year - 1900;
    tm.tm_mon = (int)month;
    tm.tm_mday = (int)day;
    tm.tm_hour = (int)hours;
    tm.tm_min = (int)minutes;
    tm.tm_sec = (int)seconds;
    
    time_t t = timegm(&tm);
    if (t != -1) {
        return JS_NewFloat64(ctx, (double)((long long)t * 1000 + (long long)ms));
    }
    return JS_NewFloat64(ctx, NAN);
}

const JSCFunctionListEntry js_date_proto_funcs[] = {
    JS_CFUNC_DEF("getTime", 0, js_date_getTime),
    JS_CFUNC_DEF("valueOf", 0, js_date_valueOf),
    JS_CFUNC_DEF("getFullYear", 0, js_date_getFullYear),
    JS_CFUNC_DEF("getUTCFullYear", 0, js_date_getUTCFullYear),
    JS_CFUNC_DEF("getMonth", 0, js_date_getMonth),
    JS_CFUNC_DEF("getUTCMonth", 0, js_date_getUTCMonth),
    JS_CFUNC_DEF("getDate", 0, js_date_getDate),
    JS_CFUNC_DEF("getUTCDate", 0, js_date_getUTCDate),
    JS_CFUNC_DEF("getDay", 0, js_date_getDay),
    JS_CFUNC_DEF("getUTCDay", 0, js_date_getUTCDay),
    JS_CFUNC_DEF("getHours", 0, js_date_getHours),
    JS_CFUNC_DEF("getUTCHours", 0, js_date_getUTCHours),
    JS_CFUNC_DEF("getMinutes", 0, js_date_getMinutes),
    JS_CFUNC_DEF("getUTCMinutes", 0, js_date_getUTCMinutes),
    JS_CFUNC_DEF("getSeconds", 0, js_date_getSeconds),
    JS_CFUNC_DEF("getUTCSeconds", 0, js_date_getUTCSeconds),
    JS_CFUNC_DEF("getMilliseconds", 0, js_date_getMilliseconds),
    JS_CFUNC_DEF("getUTCMilliseconds", 0, js_date_getUTCMilliseconds),
    JS_CFUNC_DEF("getTimezoneOffset", 0, js_date_getTimezoneOffset),
    JS_CFUNC_DEF("toString", 0, js_date_toString),
    JS_CFUNC_DEF("toDateString", 0, js_date_toDateString),
    JS_CFUNC_DEF("toTimeString", 0, js_date_toTimeString),
    JS_CFUNC_DEF("toUTCString", 0, js_date_toUTCString),
    JS_CFUNC_DEF("toISOString", 0, js_date_toISOString),
    JS_CFUNC_DEF("toJSON", 1, js_date_toJSON),
    JS_CFUNC_DEF("toLocaleString", 0, js_date_toString),
    JS_CFUNC_DEF("toLocaleDateString", 0, js_date_toDateString),
    JS_CFUNC_DEF("toLocaleTimeString", 0, js_date_toTimeString),
};
const size_t js_date_proto_funcs_count = sizeof(js_date_proto_funcs) / sizeof(js_date_proto_funcs[0]);

const JSCFunctionListEntry js_date_static_funcs[] = {
    JS_CFUNC_DEF("now", 0, js_date_now),
    JS_CFUNC_DEF("parse", 1, js_date_parse),
    JS_CFUNC_DEF("UTC", 7, js_date_UTC),
};
const size_t js_date_static_funcs_count = sizeof(js_date_static_funcs) / sizeof(js_date_static_funcs[0]);

