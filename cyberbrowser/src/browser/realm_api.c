/*
 * realm_api.c - new realms for ShadowRealm (es_extras.js): globalThis.__cyberRealm (es_extras takes it and
 * deletes it) with
 *   create()               a new realm (the ECMAScript intrinsics and es_extras.js's built-ins): its global object
 *   evaluate(global, src)  src as a Script in that realm: { value } or { syntaxError: message } or { error: message }
 * Values cross unwrapped (one runtime); es_extras wraps functions and rejects other objects.
 */
#include <string.h>
#include <stdio.h>
#include "quickjs.h"
#include "quickjs_gc_unified.h"

static const char *es_extras_src =
#include "es_extras_js.inc"
;

/* realms made here, by their global object */
#define MAX_REALMS 4096
static JSContextHandle g_realms[MAX_REALMS];
static GCValue g_globals[MAX_REALMS];
static int g_nrealms;

void using_api_install(JSContextHandle ctx, GCValue global);
void realm_api_install(JSContextHandle ctx, GCValue global);

static GCValue js_realm_create(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val; (void)argc; (void)argv;
    if (g_nrealms >= MAX_REALMS) return JS_ThrowRangeError(ctx, "too many realms");
    JSContextHandle c = JS_NewContext(JS_GetRuntime(ctx));
    if (!SAFE_VALID(c)) return JS_ThrowInternalError(ctx, "could not create a realm");
    gc_add_root((GCHandle)c);
    JS_AddIntrinsicBaseObjects(c);
    JS_AddIntrinsicEval(c);
    JS_AddIntrinsicRegExp(c);
    JS_AddIntrinsicJSON(c);
    JS_AddIntrinsicPromise(c);
    JS_AddIntrinsicMapSet(c);
    JS_AddIntrinsicTypedArrays(c);
    JS_AddIntrinsicProxy(c);
    JS_AddIntrinsicWeakRef(c);
    GCValue g = JS_GetGlobalObject(c);
    using_api_install(c, g);
    realm_api_install(c, g);
    GCValue f = JS_Eval(c, es_extras_src, strlen(es_extras_src), "<es_extras>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsFunction(c, f)) { GCValue a[1] = { g }; JS_Call(c, f, JS_UNDEFINED, 1, a); }
    if (JS_HasException(c)) JS_GetException(c);
    g_realms[g_nrealms] = c;
    g_globals[g_nrealms++] = g;
    return g;
}

static JSContextHandle realm_of(JSContextHandle ctx, GCValue global)
{
    for (int i = 0; i < g_nrealms; i++)
        if (JS_StrictEq(ctx, g_globals[i], global)) return g_realms[i];
    (void)ctx;
    return GC_HANDLE_NULL;
}

static GCValue result_obj(JSContextHandle ctx, const char *key, GCValue v)
{
    GCValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, key, v);
    return o;
}

static GCValue js_realm_evaluate(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 2) return JS_UNDEFINED;
    JSContextHandle c = realm_of(ctx, argv[0]);
    if (!SAFE_VALID(c)) return JS_ThrowTypeError(ctx, "not a realm");
    size_t len = 0;
    const char *src = JS_ToCStringLen(ctx, &len, argv[1]);
    if (!src) return JS_EXCEPTION;
    GCValue fn = JS_Eval(c, src, len, "<ShadowRealm>", JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(fn)) {
        GCValue e = JS_GetException(c);
        const char *m = JS_ToCString(c, e);
        if (JS_HasException(c)) JS_GetException(c);
        return result_obj(ctx, "syntaxError", JS_NewString(ctx, m ? m : "SyntaxError"));
    }
    GCValue r = JS_EvalFunction(c, fn);
    if (JS_IsException(r)) {
        GCValue e = JS_GetException(c);
        const char *m = JS_ToCString(c, e);
        if (JS_HasException(c)) JS_GetException(c);
        return result_obj(ctx, "error", JS_NewString(ctx, m ? m : "Error"));
    }
    return result_obj(ctx, "value", r);
}

void realm_api_install(JSContextHandle ctx, GCValue global)
{
    GCValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "create", JS_NewCFunction(ctx, js_realm_create, "create", 0));
    JS_SetPropertyStr(ctx, o, "evaluate", JS_NewCFunction(ctx, js_realm_evaluate, "evaluate", 2));
    JS_SetPropertyStr(ctx, global, "__cyberRealm", o);
}
