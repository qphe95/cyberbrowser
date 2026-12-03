/* Auto-generated split from browser_api_impl.c */
#include "cyber_profile.h"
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
#include "html_dom.h"
#include "dom_js.h"
#include "css_parser.h"
#include "css_style_decl.h"
#include "gc_value_helpers.h"
#include "platform.h"
#include "layout_api.h"
#include <stdio.h>

/* ============================================================================
 * Console API Implementation
 * ============================================================================ */

// Global console data for timers, counters, and groups
static ConsoleData g_console_data = {0};

// Helper to format a single value for console output
void console_format_value(JSContextHandle ctx, GCValue val, char *out_buf, size_t out_len) {
    (void)ctx;
    if (JS_IsUndefined(val)) {
        strncpy(out_buf, "undefined", out_len - 1);
    } else if (JS_IsNull(val)) {
        strncpy(out_buf, "null", out_len - 1);
    } else if (JS_IsBool(val)) {
        int bool_val = JS_ToBool(ctx, val);
        strncpy(out_buf, bool_val ? "true" : "false", out_len - 1);
    } else if (JS_IsNumber(val)) {
        double num;
        JS_ToFloat64(ctx, &num, val);
        if (isnan(num)) {
            strncpy(out_buf, "NaN", out_len - 1);
        } else if (isinf(num)) {
            strncpy(out_buf, num > 0 ? "Infinity" : "-Infinity", out_len - 1);
        } else {
            snprintf(out_buf, out_len, "%g", num);
        }
    } else if (JS_IsString(val)) {
        const char *str = JS_ToCString(ctx, val);
        if (str) {
            strncpy(out_buf, str, out_len - 1);
        }
    } else if (JS_IsArray(ctx, val)) {
        strncpy(out_buf, "[Array]", out_len - 1);
    } else if (JS_IsObject(val)) {
        // Check if it's an Error
        GCValue name = JS_GetPropertyStr(ctx, val, "name");
        if (JS_IsString(name)) {
            const char *name_str = JS_ToCString(ctx, name);
            if (name_str && strstr(name_str, "Error")) {
                GCValue msg = JS_GetPropertyStr(ctx, val, "message");
                const char *msg_str = JS_IsString(msg) ? JS_ToCString(ctx, msg) : "";
                snprintf(out_buf, out_len, "%s: %s", name_str, msg_str ? msg_str : "");
                return;
            }
        }
        strncpy(out_buf, "[Object]", out_len - 1);
    } else if (JS_IsFunction(ctx, val)) {
        strncpy(out_buf, "[Function]", out_len - 1);
    } else {
        strncpy(out_buf, "[unknown]", out_len - 1);
    }
    out_buf[out_len - 1] = '\0';
}

// Helper to format console arguments with printf-style formatting
void console_format_args(JSContextHandle ctx, int argc, GCValue *argv, char *out_buf, size_t out_len) {
    if (argc == 0) {
        out_buf[0] = '\0';
        return;
    }
    
    out_buf[0] = '\0';
    size_t pos = 0;
    
    // Check if first arg is a format string
    if (argc > 0 && JS_IsString(argv[0])) {
        const char *fmt = JS_ToCString(ctx, argv[0]);
        if (fmt) {
            int arg_idx = 1;
            const char *p = fmt;
            while (*p && pos < out_len - 1) {
                if (*p == '%' && arg_idx < argc) {
                    p++;
                    char specifier = *p;
                    char val_buf[1024];
                    
                    switch (specifier) {
                        case 's':
                        case 'd':
                        case 'i':
                        case 'f':
                        case 'o':
                        case 'O':
                            console_format_value(ctx, argv[arg_idx++], val_buf, sizeof(val_buf));
                            pos += snprintf(out_buf + pos, out_len - pos, "%s", val_buf);
                            break;
                        case '%':
                            out_buf[pos++] = '%';
                            break;
                        default:
                            out_buf[pos++] = '%';
                            if (pos < out_len - 1) out_buf[pos++] = specifier;
                            break;
                    }
                    if (*p) p++;
                } else {
                    out_buf[pos++] = *p++;
                }
            }
            
            // Add remaining arguments
            while (arg_idx < argc && pos < out_len - 1) {
                char val_buf[1024];
                console_format_value(ctx, argv[arg_idx++], val_buf, sizeof(val_buf));
                pos += snprintf(out_buf + pos, out_len - pos, " %s", val_buf);
            }
            out_buf[pos] = '\0';
            return;
        }
    }
    
    // Simple concatenation without format string
    for (int i = 0; i < argc && pos < out_len - 1; i++) {
        char val_buf[1024];
        console_format_value(ctx, argv[i], val_buf, sizeof(val_buf));
        if (i > 0) pos += snprintf(out_buf + pos, out_len - pos, " ");
        pos += snprintf(out_buf + pos, out_len - pos, "%s", val_buf);
    }
    out_buf[pos] = '\0';
}

// Get current time in milliseconds
#ifdef _MSC_VER
#include <windows.h>
double console_get_time_ms(void) {
    LARGE_INTEGER freq, count;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&count);
    return (double)count.QuadPart * 1000.0 / (double)freq.QuadPart;
}
#else
double console_get_time_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}
#endif

// console.log(...args)
GCValue js_console_log(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    char msg[4096];
    console_format_args(ctx, argc, argv, msg, sizeof(msg));
    
    // Add group indentation
    char indent[64] = {0};
    for (int i = 0; i < g_console_data.group_depth && i < 16; i++) {
        strcat(indent, "  ");
    }
    
    platform_log(LOG_LEVEL_INFO, "console", "%s%s", indent, msg);
    return JS_UNDEFINED;
}

// console.warn(...args)
GCValue js_console_warn(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    char msg[4096];
    console_format_args(ctx, argc, argv, msg, sizeof(msg));
    platform_log(LOG_LEVEL_WARN, "console", "%s", msg);
    return JS_UNDEFINED;
}

// console.error(...args)
GCValue js_console_error(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    char msg[4096];
    console_format_args(ctx, argc, argv, msg, sizeof(msg));
    platform_log(LOG_LEVEL_ERROR, "console", "%s", msg);
    { extern void cyber_sampler_mark(const char *msg); cyber_sampler_mark(msg); }
    /* (CYBER_LOAD_TRACE: page marks ("@@...") on the trace's clock too) */
    {
        extern double page_load_trace_clock(void);
        double lt_ = msg[0] == '@' && msg[1] == '@' ? page_load_trace_clock() : 0.0;
        extern double page_load_trace_cpu(void);
        if (lt_ > 0.0) fprintf(stderr, "[load-trace] %.1f console %.100s (cpu %.1f)\n", lt_, msg, page_load_trace_cpu());
    }
    return JS_UNDEFINED;
}

// console.info(...args)
GCValue js_console_info(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    char msg[4096];
    console_format_args(ctx, argc, argv, msg, sizeof(msg));
    platform_log(LOG_LEVEL_INFO, "console", "%s", msg);
    return JS_UNDEFINED;
}

// console.debug(...args)
GCValue js_console_debug(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    char msg[4096];
    console_format_args(ctx, argc, argv, msg, sizeof(msg));
    platform_log(LOG_LEVEL_INFO, "console", "%s", msg);
    return JS_UNDEFINED;
}

// console.trace(...args)
GCValue js_console_trace(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    char msg[4096];
    console_format_args(ctx, argc, argv, msg, sizeof(msg));
    platform_log(LOG_LEVEL_INFO, "console", "Trace: %s", msg);
    // Note: Full stack trace would require QuickJS stack inspection
    return JS_UNDEFINED;
}

// console.dir(obj) - display object properties (simplified)
GCValue js_console_dir(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 1) return JS_UNDEFINED;
    
    char msg[4096];
    if (JS_IsObject(argv[0])) {
        // Simplified - just show it's an object
        platform_log(LOG_LEVEL_INFO, "console", "[Object]");
    } else {
        console_format_value(ctx, argv[0], msg, sizeof(msg));
        platform_log(LOG_LEVEL_INFO, "console", "%s", msg);
    }
    return JS_UNDEFINED;
}

// console.dirxml(node) - display XML/DOM representation
GCValue js_console_dirxml(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 1) return JS_UNDEFINED;
    
    char msg[1024];
    console_format_value(ctx, argv[0], msg, sizeof(msg));
    platform_log(LOG_LEVEL_INFO, "console", "<Element: %s>", msg);
    return JS_UNDEFINED;
}

// console.group(label)
GCValue js_console_group(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (g_console_data.group_depth < 16) {
        char label[256] = "console.group";
        if (argc > 0) {
            console_format_value(ctx, argv[0], label, sizeof(label));
        }
        platform_log(LOG_LEVEL_INFO, "console", "%s", label);
        g_console_data.group_collapsed[g_console_data.group_depth] = 0;
        g_console_data.group_depth++;
    }
    return JS_UNDEFINED;
}

// console.groupCollapsed(label)
GCValue js_console_groupCollapsed(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (g_console_data.group_depth < 16) {
        char label[256] = "console.groupCollapsed";
        if (argc > 0) {
            console_format_value(ctx, argv[0], label, sizeof(label));
        }
        platform_log(LOG_LEVEL_INFO, "console", "%s", label);
        g_console_data.group_collapsed[g_console_data.group_depth] = 1;
        g_console_data.group_depth++;
    }
    return JS_UNDEFINED;
}

// console.groupEnd()
GCValue js_console_groupEnd(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)ctx; (void)this_val; (void)argc; (void)argv;
    if (g_console_data.group_depth > 0) {
        g_console_data.group_depth--;
    }
    return JS_UNDEFINED;
}

// console.time(label)
/* (a label: undefined the default one, anything else as a DOMString (its toString, which may throw), Console 1.2) */
static bool console_label(JSContextHandle ctx, GCValue v, char *out, size_t cap) {
    if (JS_IsUndefined(v)) { snprintf(out, cap, "default"); return true; }
    const char *str = JS_ToCString(ctx, v);
    if (!str) return false;
    snprintf(out, cap, "%s", str);
    JS_FreeCString(ctx, str);
    return true;
}
GCValue js_console_time(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    char label[CONSOLE_MAX_LABEL_LEN] = "default";
    if (argc > 0) {
        if (!console_label(ctx, argv[0], label, sizeof(label))) return JS_EXCEPTION;
    }
    
    // Find existing timer or create new one
    for (int i = 0; i < CONSOLE_MAX_TIMERS; i++) {
        if (g_console_data.timers[i].active && strcmp(g_console_data.timers[i].label, label) == 0) {
            // Timer already exists, warn
            platform_log(LOG_LEVEL_WARN, "console", "Timer '%s' already exists", label);
            return JS_UNDEFINED;
        }
    }
    
    // Find empty slot
    for (int i = 0; i < CONSOLE_MAX_TIMERS; i++) {
        if (!g_console_data.timers[i].active) {
            strncpy(g_console_data.timers[i].label, label, CONSOLE_MAX_LABEL_LEN - 1);
            g_console_data.timers[i].start_time = console_get_time_ms();
            g_console_data.timers[i].active = 1;
            g_console_data.timer_count++;
            return JS_UNDEFINED;
        }
    }
    
    platform_log(LOG_LEVEL_WARN, "console", "Too many timers");
    return JS_UNDEFINED;
}

// console.timeEnd(label)
GCValue js_console_timeEnd(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    char label[CONSOLE_MAX_LABEL_LEN] = "default";
    if (argc > 0) {
        if (!console_label(ctx, argv[0], label, sizeof(label))) return JS_EXCEPTION;
    }
    
    for (int i = 0; i < CONSOLE_MAX_TIMERS; i++) {
        if (g_console_data.timers[i].active && strcmp(g_console_data.timers[i].label, label) == 0) {
            double elapsed = console_get_time_ms() - g_console_data.timers[i].start_time;
            platform_log(LOG_LEVEL_INFO, "console", "%s: %0.3fms", label, elapsed);
            g_console_data.timers[i].active = 0;
            g_console_data.timer_count--;
            return JS_UNDEFINED;
        }
    }
    
    platform_log(LOG_LEVEL_WARN, "console", "Timer '%s' does not exist", label);
    return JS_UNDEFINED;
}

// console.timeLog(label)
GCValue js_console_timeLog(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    char label[CONSOLE_MAX_LABEL_LEN] = "default";
    if (argc > 0) {
        if (!console_label(ctx, argv[0], label, sizeof(label))) return JS_EXCEPTION;
    }
    
    for (int i = 0; i < CONSOLE_MAX_TIMERS; i++) {
        if (g_console_data.timers[i].active && strcmp(g_console_data.timers[i].label, label) == 0) {
            double elapsed = console_get_time_ms() - g_console_data.timers[i].start_time;
            platform_log(LOG_LEVEL_INFO, "console", "%s: %0.3fms", label, elapsed);
            return JS_UNDEFINED;
        }
    }
    
    platform_log(LOG_LEVEL_WARN, "console", "Timer '%s' does not exist", label);
    return JS_UNDEFINED;
}

// console.count(label)
GCValue js_console_count(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    char label[CONSOLE_MAX_LABEL_LEN] = "default";
    if (argc > 0) {
        if (!console_label(ctx, argv[0], label, sizeof(label))) return JS_EXCEPTION;
    }
    
    // Find existing counter or create new one
    for (int i = 0; i < CONSOLE_MAX_COUNTERS; i++) {
        if (g_console_data.counters[i].active && strcmp(g_console_data.counters[i].label, label) == 0) {
            g_console_data.counters[i].count++;
            platform_log(LOG_LEVEL_INFO, "console", "%s: %d", label, g_console_data.counters[i].count);
            return JS_UNDEFINED;
        }
    }
    
    // Find empty slot
    for (int i = 0; i < CONSOLE_MAX_COUNTERS; i++) {
        if (!g_console_data.counters[i].active) {
            strncpy(g_console_data.counters[i].label, label, CONSOLE_MAX_LABEL_LEN - 1);
            g_console_data.counters[i].count = 1;
            g_console_data.counters[i].active = 1;
            g_console_data.counter_count++;
            platform_log(LOG_LEVEL_INFO, "console", "%s: 1", label);
            return JS_UNDEFINED;
        }
    }
    
    platform_log(LOG_LEVEL_WARN, "console", "Too many counters");
    return JS_UNDEFINED;
}

// console.countReset(label)
GCValue js_console_countReset(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    char label[CONSOLE_MAX_LABEL_LEN] = "default";
    if (argc > 0) {
        if (!console_label(ctx, argv[0], label, sizeof(label))) return JS_EXCEPTION;
    }
    
    for (int i = 0; i < CONSOLE_MAX_COUNTERS; i++) {
        if (g_console_data.counters[i].active && strcmp(g_console_data.counters[i].label, label) == 0) {
            g_console_data.counters[i].count = 0;
            platform_log(LOG_LEVEL_INFO, "console", "%s: 0", label);
            return JS_UNDEFINED;
        }
    }
    
    platform_log(LOG_LEVEL_WARN, "console", "Counter '%s' does not exist", label);
    return JS_UNDEFINED;
}

// console.assert(condition, ...args)
GCValue js_console_assert(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 1) return JS_UNDEFINED;
    
    int condition = JS_ToBool(ctx, argv[0]);
    if (!condition) {
        char msg[4096] = "Assertion failed";
        if (argc > 1) {
            console_format_args(ctx, argc - 1, argv + 1, msg, sizeof(msg));
        }
        platform_log(LOG_LEVEL_ERROR, "console", "Assertion failed: %s", msg);
    }
    return JS_UNDEFINED;
}

// console.clear()
GCValue js_console_clear(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)ctx; (void)this_val; (void)argc; (void)argv;
    // Clear timers and counters - manually reset to avoid corrupting GCValue types
    for (int i = 0; i < CONSOLE_MAX_TIMERS; i++) {
        g_console_data.timers[i].active = 0;
    }
    for (int i = 0; i < CONSOLE_MAX_COUNTERS; i++) {
        g_console_data.counters[i].active = 0;
    }
    g_console_data.timer_count = 0;
    g_console_data.counter_count = 0;
    g_console_data.group_depth = 0;
    platform_log(LOG_LEVEL_INFO, "console", "[Console was cleared]");
    return JS_UNDEFINED;
}

/* getPropertyValue for a computed-style object. Reads from the object's own
 * properties (which are populated below), converting kebab-case names to
 * camelCase as a fallback. */
static GCValue js_computed_style_get_property_value(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (argc < 1) return JS_NewString(ctx, "");
    const char *prop = JS_ToCString(ctx, argv[0]);
    if (!prop || !prop[0]) return JS_NewString(ctx, "");

    GCValue val = JS_GetPropertyStr(ctx, this_val, prop);
    if (!JS_IsUndefined(val) && !JS_IsNull(val)) return val;

    char *camel = css_to_camel_case(prop);
    if (camel) {
        val = JS_GetPropertyStr(ctx, this_val, camel);
        if (!JS_IsUndefined(val) && !JS_IsNull(val)) {
            free(camel);
            return val;
        }
        free(camel);
    }
    return JS_NewString(ctx, "");
}

static GCValue js_computed_style_get_property_priority(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 1) return JS_NewString(ctx, "");
    const char *prop = JS_ToCString(ctx, argv[0]);
    if (!prop || !prop[0]) return JS_NewString(ctx, "");
    return JS_NewString(ctx, "");
}

static GCValue js_computed_style_item(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 1) return JS_NewString(ctx, "");
    int32_t index = 0;
    JS_ToInt32(ctx, &index, argv[0]);
    JSPropertyEnum *props = NULL;
    uint32_t prop_count = 0;
    if (JS_GetOwnPropertyNames(ctx, &props, &prop_count, this_val, JS_GPN_STRING_MASK) == 0 && props) {
        if (index >= 0 && (uint32_t)index < prop_count) {
            const char *name = JS_AtomToCString(ctx, props[index].atom);
            JS_FreePropertyEnum(ctx, props, prop_count);
            return JS_NewString(ctx, name ? name : "");
        }
        JS_FreePropertyEnum(ctx, props, prop_count);
    }
    return JS_NewString(ctx, "");
}

static GCValue js_computed_style_set_property(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (argc < 2) return JS_UNDEFINED;
    const char *prop = JS_ToCString(ctx, argv[0]);
    const char *value = JS_ToCString(ctx, argv[1]);
    if (prop && value) {
        JS_SetPropertyStr(ctx, this_val, prop, JS_NewString(ctx, value));
    }
    return JS_UNDEFINED;
}

static void js_computed_style_set_both(JSContextHandle ctx, GCValue style,
                                       const char *prop, GCValue val)
{
    JS_SetPropertyStr(ctx, style, prop, val);
    char *camel = css_to_camel_case(prop);
    if (camel && strcmp(camel, prop) != 0) {
        JS_SetPropertyStr(ctx, style, camel, val);
    }
    free(camel);
}

static void js_computed_style_inherit(JSContextHandle ctx, GCValue style, DomWrapHandle node, NodeId id)
{
    static const char *inherited_props[] = {
        "color", "font-size", "font-family", "line-height", "letter-spacing",
        "word-spacing", "text-align", "white-space", "visibility", "cursor",
        "text-transform", NULL
    };

    for (int i = 0; inherited_props[i]; i++) {
        const char *prop = inherited_props[i];
        JSAtom atom = JS_NewAtom(ctx, prop);
        if (atom == JS_ATOM_NULL) continue;

        GCValue own = css_computed_get_property(ctx, node, atom);
        if (JS_IsUndefined(own)) {
            /* Computed tables live on wrappers: unwrapped ancestors have none. */
            for (NodeId p = dom_parent(id); p; p = dom_parent(p)) {
                if (!dom_has_wrapper(p)) continue;
                DomWrapHandle pw = dom_wrap_of(dom_js_existing(p));
                if (pw == GC_HANDLE_NULL) continue;
                GCValue pval = css_computed_get_property(ctx, pw, atom);
                if (!JS_IsUndefined(pval)) {
                    js_computed_style_set_both(ctx, style, prop, pval);
                    break;
                }
            }
        }
        JS_FreeAtom(ctx, atom);
    }
}

/* The used width (or height) of the style's element, in px, or the
 * declared value when it has no block-level box. */
static GCValue js_computed_style_get_used(JSContextHandle ctx, GCValue style, bool height) {
    GCValue element = JS_GetPropertyStr(ctx, style, "__cyber_el");
    GCValue declared = JS_GetPropertyStr(ctx, style, height ? "__cyber_h" : "__cyber_w");
    LayoutQueryBox b;
    if (!JS_IsObject(element) || !layout_query_element_box(ctx, element, &b) || b.inline_level)
        return JS_IsString(declared) ? declared : JS_NewString(ctx, "auto");
    const char *bs = JS_ToCString(ctx, JS_GetPropertyStr(ctx, style, "boxSizing"));
    double v = height ? b.height : b.width;
    if (!(bs && strcmp(bs, "border-box") == 0)) {
        const char *pads[2] = { height ? "paddingTop" : "paddingLeft", height ? "paddingBottom" : "paddingRight" };
        for (int i = 0; i < 2; i++) {
            const char *p = JS_ToCString(ctx, JS_GetPropertyStr(ctx, style, pads[i]));
            if (p && strstr(p, "px")) v -= atof(p);
        }
        v -= height ? b.border_top + b.border_bottom : b.border_left + b.border_right;
    }
    char buf[32];
    snprintf(buf, sizeof(buf), "%gpx", v > 0 ? v : 0);
    return JS_NewString(ctx, buf);
}

static GCValue js_computed_style_get_used_width(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    return js_computed_style_get_used(ctx, this_val, false);
}

static GCValue js_computed_style_get_used_height(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    return js_computed_style_get_used(ctx, this_val, true);
}

static GCValue js_get_computed_style_legacy(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv);

/* Whether q, after its colons, names a pseudo-element getComputedStyle takes. */
static bool gcs_pseudo_known(const char *q, bool two)
{
    if (!two) return false;
    if (!strncasecmp(q, "-webkit-", 8)) return true;
    static const char *const plain[] = { "backdrop", "placeholder", "file-selector-button", "selection", "target-text", "search-text",
        "spelling-error", "grammar-error", "view-transition", "details-content", "column", "checkmark", "picker-icon", "interest-button" };
    for (size_t i = 0; i < sizeof plain / sizeof plain[0]; i++) if (!strcasecmp(q, plain[i])) return true;
    static const char *const fns[] = { "highlight(", "view-transition-group(", "view-transition-group-children(", "view-transition-image-pair(", "view-transition-old(",
        "view-transition-new(", "picker(", "scroll-button(" };
    for (size_t i = 0; i < sizeof fns / sizeof fns[0]; i++) {
        size_t l = strlen(fns[i]);
        if (strncasecmp(q, fns[i], l)) continue;
        const char *a = q + l;
        while (*a == ' ' || *a == '\t') a++;
        if (i == 6 && *a == '*') return true;
        /* (a name, and the end closes what's open) */
        if (!isalpha((unsigned char)*a) && *a != '_' && *a != '-' && *a != '\\' && (unsigned char)*a < 0x80) return false;
        if (i == 5 && strncasecmp(a, "select", 6)) return false;
        while (*a && *a != ')' && *a != ' ' && *a != '\t') a++;
        while (*a == ' ' || *a == '\t') a++;
        if (*a == ')') a++;
        return !*a;
    }
    return false;
}

/* getComputedStyle(element): a live, read-only CSSStyleDeclaration of the
 * element's resolved values (computed_style.c), one per element. */
GCValue js_get_computed_style(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    CP_ACC("getComputedStyle");
    GCValue element = argc > 0 ? argv[0] : JS_UNDEFINED;
    NodeId id = JS_IsObject(element) ? dom_node_of(element) : DOM_NULL;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "Failed to execute 'getComputedStyle' on 'Window': 1 argument required, but only 0 present.");
    if (!id) return js_get_computed_style_legacy(ctx, this_val, argc, argv);
    if (dom_kind(id) != DOM_K_ELEMENT)
        return JS_ThrowTypeError(ctx, "Failed to execute 'getComputedStyle' on 'Window': parameter 1 is not of type 'Element'.");
    /* (an element of a frame's document: styled where it is, in that realm) */
    {
        extern void frame_api_sync_size(JSContextHandle ctx);
        extern bool frame_other_realm_of_document(JSContextHandle ctx, NodeId doc, JSContextHandle *out);
        NodeId od = dom_owner(id);
        JSContextHandle rc;
        if (od && frame_other_realm_of_document(ctx, od, &rc)) {
            GCValue a2[2] = { dom_js(rc, id), argc > 1 ? argv[1] : JS_UNDEFINED };
            return js_get_computed_style(rc, JS_UNDEFINED, argc > 1 ? 2 : 1, a2);
        }
        frame_api_sync_size(ctx);
    }
    /* (a pseudo-element: ::before / ::after, the legacy one-colon forms too) */
    int ps = 0;
    if (argc > 1 && JS_IsString(argv[1])) {
        size_t raw_n = 0;
        const char *raw = JS_ToCStringLen(ctx, &raw_n, argv[1]);
        /* (a NUL in it: no pseudo-element) */
        if (raw && strlen(raw) != raw_n) { JS_FreeCString(ctx, raw); return css_style_decl_new_empty_readonly(ctx); }
        /* (escapes read as what they stand for) */
        char dec[160];
        const char *p = NULL;
        if (raw && strchr(raw, '\\')) {
            size_t k = 0;
            for (const char *c = raw; *c && k + 8 < sizeof dec; ) {
                if (*c == '\\' && c[1]) {
                    c++;
                    if (isxdigit((unsigned char)*c)) {
                        unsigned v = 0;
                        int d = 0;
                        while (d < 6 && isxdigit((unsigned char)*c)) { v = v * 16 + (unsigned)(isdigit((unsigned char)*c) ? *c - '0' : (tolower((unsigned char)*c) - 'a' + 10)); c++; d++; }
                        if (*c == ' ') c++;
                        dec[k++] = v < 0x80 && v ? (char)v : '?';
                    } else dec[k++] = *c++;
                } else dec[k++] = *c++;
            }
            dec[k] = 0;
            p = dec;
        } else p = raw;
        if (p) {
            const char *q = p[0] == ':' ? (p[1] == ':' ? p + 2 : p + 1) : NULL;
            if (q && !strcasecmp(q, "before")) ps = 1;
            else if (q && !strcasecmp(q, "after")) ps = 2;
            else if (q && !strcasecmp(q, "first-letter")) ps = 3;
            else if (q && !strcasecmp(q, "first-line")) ps = 4;
            else if (q && p[1] == ':' && !strcasecmp(q, "marker")) ps = 5;
            else if (q && p[1] == ':' && !strcasecmp(q, "scroll-marker")) ps = 6;
            else if (q && p[1] == ':' && !strcasecmp(q, "scroll-marker-group")) ps = 8;
            /* (what doesn't parse has no style at all) */
            else if (q && (strchr(q, '(') || strchr(q, ')') || strchr(q, ':'))) {
                GCValue fn = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyberSelectorValid");
                if (JS_IsFunction(ctx, fn)) {
                    size_t pl = strlen(p);
                    char *full = (char *)malloc(pl + 2);
                    if (full) {
                        full[0] = '*';
                        memcpy(full + 1, p, pl + 1);
                        GCValue arg = JS_NewString(ctx, full);
                        GCValue ok = JS_Call(ctx, fn, JS_UNDEFINED, 1, &arg);
                        free(full);
                        if (JS_IsBool(ok) && !JS_ToBool(ctx, ok)) {
                            JS_FreeCString(ctx, raw);
                            return css_style_decl_new_empty_readonly(ctx);
                        }
                    }
                }
            }
            /* (the highlights: by their names) */
            if (q && !ps && p[1] == ':' && gcs_pseudo_known(q, true) &&
                (!strcasecmp(q, "selection") || !strcasecmp(q, "target-text") || !strcasecmp(q, "search-text") ||
                 !strcasecmp(q, "spelling-error") || !strcasecmp(q, "grammar-error") || !strncasecmp(q, "highlight(", 10))) {
                char hn[96];
                size_t k = 0;
                for (const char *c = q; *c && k + 1 < sizeof hn; c++) if (!isspace((unsigned char)*c)) hn[k++] = (char)tolower((unsigned char)*c);
                hn[k] = 0;
                if (!strncmp(hn, "highlight(", 10) && hn[k - 1] != ')' && k + 1 < sizeof hn) { hn[k++] = ')'; hn[k] = 0; }
                ps = layout_highlight_code(hn);
            }
            /* (with colons, what isn't a pseudo-element has no style at all) */
            if (q && !ps && !gcs_pseudo_known(q, p[1] == ':')) {
                JS_FreeCString(ctx, raw);
                return css_style_decl_new_empty_readonly(ctx);
            }
            JS_FreeCString(ctx, raw);
        }
    }
    const char *key = ps == 1 ? "__cyber_cs_before" : ps == 2 ? "__cyber_cs_after" : ps == 3 ? "__cyber_cs_letter" : ps == 4 ? "__cyber_cs_line" : ps == 5 ? "__cyber_cs_list_marker" : ps == 6 ? "__cyber_cs_marker"
                    : ps == 8 ? "__cyber_cs_marker_group" : "__cyber_cs";
    char hkey[32];
    if (ps >= 20) { snprintf(hkey, sizeof hkey, "__cyber_cs_hl%d", ps); key = hkey; }
    GCValue cached = JS_GetPropertyStr(ctx, element, key);
    if (css_style_decl_is(ctx, cached)) return cached;
    GCValue cs = ps ? css_style_decl_new_computed_pseudo(ctx, id, ps) : css_style_decl_new_computed(ctx, id);
    if (JS_IsException(cs)) return cs;
    JS_DefinePropertyValueStr(ctx, element, key, cs, JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    return cs;
}

/* getComputedStyle of an object that is not a store node: the old table
 * of defaults (kept for the objects scripts pass that are not elements). */
static GCValue js_get_computed_style_legacy(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    GCValue element = argc > 0 ? argv[0] : JS_UNDEFINED;
    GCValue pseudo = argc > 1 ? argv[1] : JS_UNDEFINED;
    bool has_pseudo = JS_IsString(pseudo);

    /* Unchanged document (no DOM, style or layout change since the last
     * call for this element): the previous answer still holds. */
    uint64_t stamp = dom_change_stamp();
    if (JS_IsObject(element) && !has_pseudo) {
        GCValue cached = JS_GetPropertyStr(ctx, element, "__cyber_cs");
        if (JS_IsObject(cached)) {
            double s = -1.0;
            JS_ToFloat64(ctx, &s, JS_GetPropertyStr(ctx, element, "__cyber_cs_stamp"));
            if (s == (double)stamp) return cached;
        }
    }

    GCValue style = JS_NewObject(ctx);
    if (JS_IsException(style)) return style;

    /* Provide defaults for properties that large minified bundles read
     * directly. This prevents non-fatal TypeErrors such as
     * "cannot read property 'replace' of undefined". */
    static const char *default_props[][2] = {
        {"fontSize", "16px"},
        {"color", "rgb(0, 0, 0)"},
        {"backgroundColor", "rgba(0, 0, 0, 0)"},
        {"display", "block"},
        {"visibility", "visible"},
        {"overflow", "visible"},
        {"overflowX", "visible"},
        {"overflowY", "visible"},
        {"direction", "ltr"},
        {"zIndex", "auto"},
        {"lineHeight", "normal"},
        {"opacity", "1"},
        {"transitionDuration", "0s"},
        {"width", "auto"},
        {"height", "auto"},
        {"marginTop", "0px"},
        {"marginRight", "0px"},
        {"marginBottom", "0px"},
        {"marginLeft", "0px"},
        {"paddingTop", "0px"},
        {"paddingRight", "0px"},
        {"paddingBottom", "0px"},
        {"paddingLeft", "0px"},
        {"border", "0px none rgb(0, 0, 0)"},
        {"position", "static"},
        {"top", "auto"},
        {"left", "auto"},
        {"right", "auto"},
        {"bottom", "auto"},
        {"transform", "none"},
        {"pointerEvents", "auto"},
        {"whiteSpace", "normal"},
        {"textAlign", "start"},
        {"float", "none"},
        {"clear", "none"},
        {"boxSizing", "content-box"},
        {"fontFamily", "\"Times New Roman\""},
        {"fontWeight", "400"},
        {"letterSpacing", "normal"},
        {"wordSpacing", "normal"},
        {"verticalAlign", "baseline"},
        {"cursor", "auto"},
    };
    for (size_t i = 0; i < sizeof(default_props)/sizeof(default_props[0]); i++) {
        JS_SetPropertyStr(ctx, style, default_props[i][0],
                          JS_NewString(ctx, default_props[i][1]));
    }

    JS_SetPropertyStr(ctx, style, "getPropertyValue",
        JS_NewCFunction(ctx, js_computed_style_get_property_value, "getPropertyValue", 1));
    JS_SetPropertyStr(ctx, style, "getPropertyPriority",
        JS_NewCFunction(ctx, js_computed_style_get_property_priority, "getPropertyPriority", 1));
    JS_SetPropertyStr(ctx, style, "item",
        JS_NewCFunction(ctx, js_computed_style_item, "item", 1));
    JS_SetPropertyStr(ctx, style, "setProperty",
        JS_NewCFunction(ctx, js_computed_style_set_property, "setProperty", 3));

    DomWrapHandle node = dom_wrap_of(element);
    NodeId node_id = dom_node_of(element);
    if (node != GC_HANDLE_NULL && node_id) {
        /* Merge the element's inline style object so getComputedStyle reflects
         * properties set via element.style.foo even before layout runs. */
        GCValue inline_style = JS_GetPropertyStr(ctx, element, "style");
        if (css_style_decl_is(ctx, inline_style)) {
            int nd = css_style_decl_count(ctx, inline_style);
            for (int i = 0; i < nd; i++) {
                const char *name, *value;
                if (!css_style_decl_at(ctx, inline_style, i, &name, &value, NULL)) continue;
                JS_SetPropertyStr(ctx, style, name, JS_NewString(ctx, value));
                char *camel = css_to_camel_case(name);
                if (camel && strcmp(camel, name)) JS_SetPropertyStr(ctx, style, camel, JS_NewString(ctx, value));
                free(camel);
            }
        } else if (JS_IsObject(inline_style)) {
            JSPropertyEnum *props = NULL;
            uint32_t prop_count = 0;
            if (JS_GetOwnPropertyNames(ctx, &props, &prop_count, inline_style, JS_GPN_STRING_MASK) == 0 && props) {
                for (uint32_t i = 0; i < prop_count; i++) {
                    const char *key_str = JS_AtomToCString(ctx, props[i].atom);
                    if (!key_str) continue;
                    // Skip methods and vendor-seed properties.
                    if (strcmp(key_str, "getPropertyValue") == 0 ||
                        strcmp(key_str, "getPropertyPriority") == 0 ||
                        strcmp(key_str, "setProperty") == 0 ||
                        strcmp(key_str, "removeProperty") == 0 ||
                        strcmp(key_str, "animationTimingFunction") == 0) {
                        continue;
                    }
                    GCValue val = JS_GetPropertyStr(ctx, inline_style, key_str);
                    if (JS_IsString(val)) {
                        JS_SetPropertyStr(ctx, style, key_str, val);
                    }
                }
                JS_FreePropertyEnum(ctx, props, prop_count);
            }
        }

        /* Override defaults and inline styles with the actual computed
         * properties stored for this node (the table contains both kebab-case
         * and camelCase keys). */
        GCHandle cs_handle = SAFE_GET_OR(node, DomWrapHandle, computed_style, GC_HANDLE_NULL);
        if (cs_handle != GC_HANDLE_NULL) {
            CssComputedStyle *cs = (CssComputedStyle *)gc_deref(cs_handle);
            if (cs && cs->properties) {
                LFHashTable *t = cs->properties;
                for (uint32_t i = 0; i < t->bucket_count; i++) {
                    if (t->buckets[i].state == LF_HASH_OCCUPIED &&
                        t->buckets[i].value != GC_HANDLE_NULL) {
                        JSAtom prop_atom = (JSAtom)t->buckets[i].key;
                        const char *prop_str = JS_AtomToCString(ctx, prop_atom);
                        if (prop_str) {
                            GCValue val = GC_MKHANDLE(JS_TAG_STRING, t->buckets[i].value);
                            JS_SetPropertyStr(ctx, style, prop_str, val);
                            /* JS_ToCString/JS_AtomToCString in this QuickJS
                             * fork return pointers into GC-managed strings; no
                             * explicit free is required. */
                        }
                    }
                }
            }
        }

        /* Inherit from ancestors for properties that should cascade. */
        js_computed_style_inherit(ctx, style, node, node_id);

        /* font-size computes to px: a relative declaration (62.5%, 1.2em,
         * larger) that reached the object above is resolved by layout. */
        const char *fs = JS_ToCString(ctx, JS_GetPropertyStr(ctx, style, "fontSize"));
        size_t fl = fs ? strlen(fs) : 0;
        if (!fs || fl < 3 || strcmp(fs + fl - 2, "px") != 0) {
            double px = 0.0;
            if (layout_query_font_size(ctx, element, &px)) {
                char buf[32];
                snprintf(buf, sizeof(buf), "%gpx", px);
                JS_SetPropertyStr(ctx, style, "fontSize", JS_NewString(ctx, buf));
                JS_SetPropertyStr(ctx, style, "font-size", JS_NewString(ctx, buf));
            }
        }
        /* width and height resolve to their used values in px for a rendered
         * box (CSSOM 9, "resolved value"): what scripts measure layout by.
         * Read through accessors, so only a script that reads them lays out. */
        if (!has_pseudo) {
            JS_DefinePropertyValueStr(ctx, style, "__cyber_el", element, JS_PROP_CONFIGURABLE);
            static const struct { const char *name; JSCFunction *get; } used[] = {
                { "width", js_computed_style_get_used_width }, { "height", js_computed_style_get_used_height },
            };
            for (int i = 0; i < 2; i++) {
                JS_DefinePropertyValueStr(ctx, style, i ? "__cyber_h" : "__cyber_w",
                                          JS_GetPropertyStr(ctx, style, used[i].name), JS_PROP_CONFIGURABLE);
                JSAtom a = JS_NewAtom(ctx, used[i].name);
                JS_DeleteProperty(ctx, style, a, 0);
                JS_DefinePropertyGetSet(ctx, style, a, JS_NewCFunction(ctx, used[i].get, used[i].name, 0),
                                        JS_UNDEFINED, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
                JS_FreeAtom(ctx, a);
            }
        }
        /* The answer may have forced a layout: stamp it after. */
        if (!has_pseudo) {
            JS_DefinePropertyValueStr(ctx, element, "__cyber_cs", style, JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
            JS_DefinePropertyValueStr(ctx, element, "__cyber_cs_stamp", JS_NewFloat64(ctx, (double)dom_change_stamp()),
                                      JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
        }
    }
    return style;
}

