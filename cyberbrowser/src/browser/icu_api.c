/*
 * icu_api.c - the system ICU (Windows 10 1903+: icu.dll, unversioned C API) for intl.js and temporal.js:
 * the time zone database (identifiers, canonical ids, offsets, transitions) and the non-Gregorian calendars'
 * months (chinese, dangi, hebrew, islamic*, persian, indian, coptic, ethiopic...).  Loaded on first use;
 * without icu.dll every function reports nothing (null / empty) and the JS falls back to its own tables.
 *
 * globalThis.__cyberICU (intl.js takes it and deletes it):
 *   tzIds()                 every zone id ICU knows (with links)
 *   tzCanonical(id)         [canonical id, isSystemId] or null when ICU does not know id
 *   tzOffset(id, ms)        total UTC offset (ms) at UTC time ms
 *   tzTransition(id, ms, dir)  the next (dir > 0) or previous transition strictly after/before ms, or null
 *   calYear(cal, ms | null, extYear)  the calendar year containing UTC day ms (or with that extended year):
 *                           [extendedYear, era, yearOfEra, startMs, m0, leap0, len0, m1, leap1, len1, ...]
 *   tzVersion(), version()
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "quickjs.h"
#ifdef _WIN32
#include <windows.h>
#endif

typedef uint16_t UChar;
typedef int UErrorCode;
typedef void UCalendar;
typedef void UEnumeration;
typedef double UDate;
#define U_FAILURE(e) ((e) > 0)
enum { UCAL_ERA = 0, UCAL_YEAR = 1, UCAL_MONTH = 2, UCAL_DATE = 5, UCAL_DAY_OF_YEAR = 6, UCAL_ZONE_OFFSET = 15, UCAL_DST_OFFSET = 16,
       UCAL_EXTENDED_YEAR = 19, UCAL_IS_LEAP_MONTH = 22 };
enum { UCAL_ACTUAL_MAXIMUM = 5 };
enum { UCAL_TZ_TRANSITION_NEXT = 0, UCAL_TZ_TRANSITION_PREVIOUS = 2 };

static struct {
    int tried, ok;
    UCalendar *(*open)(const UChar *, int32_t, const char *, int, UErrorCode *);
    void (*close)(UCalendar *);
    void (*setMillis)(UCalendar *, UDate, UErrorCode *);
    UDate (*getMillis)(const UCalendar *, UErrorCode *);
    int32_t (*get)(const UCalendar *, int, UErrorCode *);
    void (*set)(UCalendar *, int, int32_t);
    void (*clear)(UCalendar *);
    int32_t (*getLimit)(const UCalendar *, int, int, UErrorCode *);
    signed char (*transition)(const UCalendar *, int, UDate *, UErrorCode *);
    void (*setGregorianChange)(UCalendar *, UDate, UErrorCode *);
    UEnumeration *(*zoneEnum)(int, const char *, const int32_t *, UErrorCode *);
    const char *(*enumNext)(UEnumeration *, int32_t *, UErrorCode *);
    void (*enumClose)(UEnumeration *);
    int32_t (*canonical)(const UChar *, int32_t, UChar *, int32_t, signed char *, UErrorCode *);
    const char *(*tzDataVersion)(UErrorCode *);
    void (*getVersion)(uint8_t *);
} icu;

static int icu_load(void)
{
    if (icu.tried) return icu.ok;
    icu.tried = 1;
#ifdef _WIN32
    if (getenv("CYBER_NO_ICU")) return 0;
    HMODULE m = LoadLibraryA("icu.dll");
    if (!m) return 0;
#define SYM(f, n) if (!(*(FARPROC *)&icu.f = GetProcAddress(m, n))) return 0
    SYM(open, "ucal_open"); SYM(close, "ucal_close"); SYM(setMillis, "ucal_setMillis"); SYM(getMillis, "ucal_getMillis");
    SYM(get, "ucal_get"); SYM(set, "ucal_set"); SYM(clear, "ucal_clear"); SYM(getLimit, "ucal_getLimit");
    SYM(transition, "ucal_getTimeZoneTransitionDate"); SYM(setGregorianChange, "ucal_setGregorianChange");
    SYM(zoneEnum, "ucal_openTimeZoneIDEnumeration"); SYM(enumNext, "uenum_next"); SYM(enumClose, "uenum_close");
    SYM(canonical, "ucal_getCanonicalTimeZoneID"); SYM(tzDataVersion, "ucal_getTZDataVersion"); SYM(getVersion, "u_getVersion");
#undef SYM
    icu.ok = 1;
#endif
    return icu.ok;
}

static int widen(const char *s, UChar *out, int cap)
{
    int n = 0;
    for (; s[n] && n < cap - 1; n++) out[n] = (unsigned char)s[n];
    out[n] = 0;
    return n;
}

/* calendars and zones opened so far: a small cache keyed by "zone|locale" */
#define NCACHE 48
static struct { char key[128]; UCalendar *cal; } g_cache[NCACHE];
static int g_ncache;
static UCalendar *cal_get(const char *zone, const char *calendar)
{
    char key[128];
    snprintf(key, sizeof key, "%s|%s", zone, calendar ? calendar : "");
    for (int i = 0; i < g_ncache; i++) if (!strcmp(g_cache[i].key, key)) return g_cache[i].cal;
    UChar z[96];
    int zl = widen(zone, z, 96);
    char loc[96];
    snprintf(loc, sizeof loc, calendar && calendar[0] ? "en@calendar=%s" : "en", calendar);
    UErrorCode e = 0;
    UCalendar *c = icu.open(z, zl, loc, calendar && calendar[0] ? 0 : 1, &e);
    if (U_FAILURE(e) || !c) return NULL;
    e = 0;
    icu.setGregorianChange(c, -8.64e15, &e);
    if (g_ncache == NCACHE) { icu.close(g_cache[0].cal); memmove(g_cache, g_cache + 1, sizeof g_cache[0] * (NCACHE - 1)); g_ncache--; }
    snprintf(g_cache[g_ncache].key, sizeof g_cache[0].key, "%s", key);
    g_cache[g_ncache++].cal = c;
    return c;
}

static const char *arg_str(JSContextHandle ctx, int argc, GCValue *argv, int i)
{
    if (i >= argc) return NULL;
    return JS_ToCString(ctx, argv[i]);
}

static GCValue js_tz_ids(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val; (void)argc; (void)argv;
    GCValue arr = JS_NewArray(ctx);
    if (!icu_load()) return arr;
    UErrorCode e = 0;
    UEnumeration *en = icu.zoneEnum(0, NULL, NULL, &e);
    if (U_FAILURE(e) || !en) return arr;
    uint32_t n = 0;
    for (;;) {
        int32_t len = 0;
        e = 0;
        const char *s = icu.enumNext(en, &len, &e);
        if (!s || U_FAILURE(e)) break;
        JS_SetPropertyUint32(ctx, arr, n++, JS_NewString(ctx, s));
    }
    icu.enumClose(en);
    return arr;
}

static GCValue js_tz_canonical(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    const char *id = arg_str(ctx, argc, argv, 0);
    if (!id || !icu_load()) return JS_NULL;
    UChar in[96], out[96];
    int n = widen(id, in, 96);
    signed char sys = 0;
    UErrorCode e = 0;
    int32_t len = icu.canonical(in, n, out, 96, &sys, &e);
    if (U_FAILURE(e) || len <= 0 || len >= 96) return JS_NULL;
    char buf[96];
    for (int i = 0; i < len; i++) buf[i] = (char)out[i];
    buf[len] = 0;
    GCValue arr = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, arr, 0, JS_NewString(ctx, buf));
    JS_SetPropertyUint32(ctx, arr, 1, JS_NewBool(ctx, sys != 0));
    return arr;
}

static GCValue js_tz_offset(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    const char *id = arg_str(ctx, argc, argv, 0);
    double ms = 0;
    if (!id || argc < 2 || JS_ToFloat64(ctx, &ms, argv[1]) || !icu_load()) return JS_NULL;
    UCalendar *c = cal_get(id, NULL);
    if (!c) return JS_NULL;
    UErrorCode e = 0;
    icu.setMillis(c, ms, &e);
    int32_t z = icu.get(c, UCAL_ZONE_OFFSET, &e), d = icu.get(c, UCAL_DST_OFFSET, &e);
    if (U_FAILURE(e)) return JS_NULL;
    return JS_NewFloat64(ctx, (double)z + d);
}

static GCValue js_tz_transition(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    const char *id = arg_str(ctx, argc, argv, 0);
    double ms = 0, dir = 1;
    if (!id || argc < 3 || JS_ToFloat64(ctx, &ms, argv[1]) || JS_ToFloat64(ctx, &dir, argv[2]) || !icu_load()) return JS_NULL;
    UCalendar *c = cal_get(id, NULL);
    if (!c) return JS_NULL;
    UErrorCode e = 0;
    icu.setMillis(c, ms, &e);
    UDate t = 0;
    signed char ok = icu.transition(c, dir > 0 ? UCAL_TZ_TRANSITION_NEXT : UCAL_TZ_TRANSITION_PREVIOUS, &t, &e);
    if (U_FAILURE(e) || !ok) return JS_NULL;
    return JS_NewFloat64(ctx, t);
}

/* calYear(cal, ms | null, extYear) */
static GCValue js_cal_year(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    const char *calname = arg_str(ctx, argc, argv, 0);
    if (!calname || argc < 3 || !icu_load()) return JS_NULL;
    UCalendar *c = cal_get("UTC", calname);
    if (!c) return JS_NULL;
    UErrorCode e = 0;
    int32_t ey;
    if (!JS_IsNull(argv[1]) && !JS_IsUndefined(argv[1])) {
        double ms;
        if (JS_ToFloat64(ctx, &ms, argv[1])) return JS_NULL;
        icu.setMillis(c, ms, &e);
        ey = icu.get(c, UCAL_EXTENDED_YEAR, &e);
    } else {
        if (JS_ToInt32(ctx, &ey, argv[2])) return JS_NULL;
    }
    /* the year's first day */
    icu.clear(c);
    icu.set(c, UCAL_EXTENDED_YEAR, ey);
    icu.set(c, UCAL_MONTH, 0);
    icu.set(c, UCAL_IS_LEAP_MONTH, 0);
    icu.set(c, UCAL_DATE, 1);
    double start = icu.getMillis(c, &e);
    if (U_FAILURE(e)) return JS_NULL;
    icu.setMillis(c, start, &e);
    /* (a lenient month 0 can land in the year before: step forward to the year) */
    for (int k = 0; k < 400 && icu.get(c, UCAL_EXTENDED_YEAR, &e) < ey; k++) { start += 86400000.0; icu.setMillis(c, start, &e); }
    for (int k = 0; k < 400; k++) {
        icu.setMillis(c, start - 86400000.0, &e);
        if (icu.get(c, UCAL_EXTENDED_YEAR, &e) != ey) break;
        start -= 86400000.0;
    }
    icu.setMillis(c, start, &e);
    GCValue arr = JS_NewArray(ctx);
    uint32_t n = 0;
    JS_SetPropertyUint32(ctx, arr, n++, JS_NewInt32(ctx, ey));
    JS_SetPropertyUint32(ctx, arr, n++, JS_NewInt32(ctx, icu.get(c, UCAL_ERA, &e)));
    JS_SetPropertyUint32(ctx, arr, n++, JS_NewInt32(ctx, icu.get(c, UCAL_YEAR, &e)));
    JS_SetPropertyUint32(ctx, arr, n++, JS_NewFloat64(ctx, start));
    double cur = start;
    for (int k = 0; k < 14; k++) {
        icu.setMillis(c, cur, &e);
        if (U_FAILURE(e) || icu.get(c, UCAL_EXTENDED_YEAR, &e) != ey) break;
        int32_t mo = icu.get(c, UCAL_MONTH, &e), leap = icu.get(c, UCAL_IS_LEAP_MONTH, &e);
        int32_t len = icu.getLimit(c, UCAL_DATE, UCAL_ACTUAL_MAXIMUM, &e);
        if (U_FAILURE(e) || len <= 0) break;
        JS_SetPropertyUint32(ctx, arr, n++, JS_NewInt32(ctx, mo));
        JS_SetPropertyUint32(ctx, arr, n++, JS_NewInt32(ctx, leap));
        JS_SetPropertyUint32(ctx, arr, n++, JS_NewInt32(ctx, len));
        cur += len * 86400000.0;
    }
    return arr;
}

static GCValue js_tz_version(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val; (void)argc; (void)argv;
    if (!icu_load()) return JS_NULL;
    UErrorCode e = 0;
    const char *v = icu.tzDataVersion(&e);
    return v && !U_FAILURE(e) ? JS_NewString(ctx, v) : JS_NULL;
}

static GCValue js_version(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val; (void)argc; (void)argv;
    if (!icu_load()) return JS_NULL;
    uint8_t v[4] = { 0 };
    icu.getVersion(v);
    char buf[32];
    snprintf(buf, sizeof buf, "%d.%d.%d", v[0], v[1], v[2]);
    return JS_NewString(ctx, buf);
}

/* ---- formatting (numbers, plural rules) ---- */
typedef void UNumberFormatter;
typedef void UFormattedNumber;
typedef void UNumberRangeFormatter;
typedef void UFormattedNumberRange;
typedef void UFormattedValue;
typedef void UConstrainedFieldPosition;
typedef void UPluralRules;
static struct {
    int tried, ok;
    UNumberFormatter *(*nfOpen)(const UChar *, int32_t, const char *, void *, UErrorCode *);
    void (*nfClose)(UNumberFormatter *);
    UFormattedNumber *(*nfOpenResult)(UErrorCode *);
    void (*nfCloseResult)(UFormattedNumber *);
    void (*nfDouble)(const UNumberFormatter *, double, UFormattedNumber *, UErrorCode *);
    void (*nfDecimal)(const UNumberFormatter *, const char *, int32_t, UFormattedNumber *, UErrorCode *);
    const UFormattedValue *(*nfAsValue)(const UFormattedNumber *, UErrorCode *);
    UNumberRangeFormatter *(*nrOpen)(const UChar *, int32_t, int, int, const char *, void *, UErrorCode *);
    void (*nrClose)(UNumberRangeFormatter *);
    UFormattedNumberRange *(*nrOpenResult)(UErrorCode *);
    void (*nrCloseResult)(UFormattedNumberRange *);
    void (*nrDecimal)(const UNumberRangeFormatter *, const char *, int32_t, const char *, int32_t, UFormattedNumberRange *, UErrorCode *);
    const UFormattedValue *(*nrAsValue)(const UFormattedNumberRange *, UErrorCode *);
    const UChar *(*fvString)(const UFormattedValue *, int32_t *, UErrorCode *);
    signed char (*fvNext)(const UFormattedValue *, UConstrainedFieldPosition *, UErrorCode *);
    UConstrainedFieldPosition *(*cfOpen)(UErrorCode *);
    void (*cfClose)(UConstrainedFieldPosition *);
    int32_t (*cfCategory)(const UConstrainedFieldPosition *, UErrorCode *);
    int32_t (*cfField)(const UConstrainedFieldPosition *, UErrorCode *);
    void (*cfIndexes)(const UConstrainedFieldPosition *, int32_t *, int32_t *, UErrorCode *);
    UPluralRules *(*prOpen)(const char *, int, UErrorCode *);
    void (*prClose)(UPluralRules *);
    int32_t (*prSelectFormatted)(const UPluralRules *, const UFormattedNumber *, UChar *, int32_t, UErrorCode *);
    UEnumeration *(*prKeywords)(const UPluralRules *, UErrorCode *);
} fmt;
static int fmt_load(void)
{
    if (fmt.tried) return fmt.ok;
    fmt.tried = 1;
#ifdef _WIN32
    if (!icu_load()) return 0;
    HMODULE m = GetModuleHandleA("icu.dll");
    if (!m) return 0;
#define SYM(f, n) if (!(*(FARPROC *)&fmt.f = GetProcAddress(m, n))) return 0
    SYM(nfOpen, "unumf_openForSkeletonAndLocaleWithError"); SYM(nfClose, "unumf_close"); SYM(nfOpenResult, "unumf_openResult");
    SYM(nfCloseResult, "unumf_closeResult"); SYM(nfDouble, "unumf_formatDouble"); SYM(nfDecimal, "unumf_formatDecimal");
    SYM(nfAsValue, "unumf_resultAsValue");
    SYM(nrOpen, "unumrf_openForSkeletonWithCollapseAndIdentityFallback"); SYM(nrClose, "unumrf_close"); SYM(nrOpenResult, "unumrf_openResult");
    SYM(nrCloseResult, "unumrf_closeResult"); SYM(nrDecimal, "unumrf_formatDecimalRange"); SYM(nrAsValue, "unumrf_resultAsValue");
    SYM(fvString, "ufmtval_getString"); SYM(fvNext, "ufmtval_nextPosition");
    SYM(cfOpen, "ucfpos_open"); SYM(cfClose, "ucfpos_close"); SYM(cfCategory, "ucfpos_getCategory"); SYM(cfField, "ucfpos_getField");
    SYM(cfIndexes, "ucfpos_getIndexes");
    SYM(prOpen, "uplrules_openForType"); SYM(prClose, "uplrules_close"); SYM(prSelectFormatted, "uplrules_selectFormatted"); SYM(prKeywords, "uplrules_getKeywords");
#undef SYM
    fmt.ok = 1;
#endif
    return fmt.ok;
}

/* UTF-8 <-> UTF-16 (for skeletons, which are ASCII, and results, which are not) */
static int utf8_to_utf16(const char *s, UChar *out, int cap)
{
    int n = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p && n < cap - 2) {
        uint32_t c = *p++;
        if (c >= 0xF0 && p[0] && p[1] && p[2]) { c = ((c & 7) << 18) | ((p[0] & 63) << 12) | ((p[1] & 63) << 6) | (p[2] & 63); p += 3; }
        else if (c >= 0xE0 && p[0] && p[1]) { c = ((c & 15) << 12) | ((p[0] & 63) << 6) | (p[1] & 63); p += 2; }
        else if (c >= 0xC0 && p[0]) { c = ((c & 31) << 6) | (p[0] & 63); p += 1; }
        if (c >= 0x10000) { c -= 0x10000; out[n++] = (UChar)(0xD800 + (c >> 10)); out[n++] = (UChar)(0xDC00 + (c & 1023)); }
        else out[n++] = (UChar)c;
    }
    out[n] = 0;
    return n;
}
static GCValue new_string16(JSContextHandle ctx, const UChar *s, int32_t len)
{
    char *b = (char *)malloc((size_t)len * 3 + 1);
    if (!b) return JS_EXCEPTION;
    size_t n = 0;
    for (int32_t i = 0; i < len; i++) {
        uint32_t c = s[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < len && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) { c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00); i++; }
        if (c < 0x80) b[n++] = (char)c;
        else if (c < 0x800) { b[n++] = (char)(0xC0 | (c >> 6)); b[n++] = (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { b[n++] = (char)(0xE0 | (c >> 12)); b[n++] = (char)(0x80 | ((c >> 6) & 63)); b[n++] = (char)(0x80 | (c & 63)); }
        else { b[n++] = (char)(0xF0 | (c >> 18)); b[n++] = (char)(0x80 | ((c >> 12) & 63)); b[n++] = (char)(0x80 | ((c >> 6) & 63)); b[n++] = (char)(0x80 | (c & 63)); }
    }
    GCValue v = JS_NewStringLen(ctx, b, n);
    free(b);
    return v;
}
/* [string, category, field, start, limit, ...] of a formatted value */
static GCValue fv_to_js(JSContextHandle ctx, const UFormattedValue *fv)
{
    UErrorCode e = 0;
    int32_t len = 0;
    const UChar *s = fmt.fvString(fv, &len, &e);
    if (U_FAILURE(e) || !s) return JS_NULL;
    GCValue arr = JS_NewArray(ctx);
    uint32_t n = 0;
    JS_SetPropertyUint32(ctx, arr, n++, new_string16(ctx, s, len));
    UConstrainedFieldPosition *cf = fmt.cfOpen(&e);
    if (U_FAILURE(e) || !cf) return arr;
    while (fmt.fvNext(fv, cf, &e) && !U_FAILURE(e)) {
        int32_t a = 0, b = 0;
        fmt.cfIndexes(cf, &a, &b, &e);
        JS_SetPropertyUint32(ctx, arr, n++, JS_NewInt32(ctx, fmt.cfCategory(cf, &e)));
        JS_SetPropertyUint32(ctx, arr, n++, JS_NewInt32(ctx, fmt.cfField(cf, &e)));
        JS_SetPropertyUint32(ctx, arr, n++, JS_NewInt32(ctx, a));
        JS_SetPropertyUint32(ctx, arr, n++, JS_NewInt32(ctx, b));
    }
    fmt.cfClose(cf);
    return arr;
}
/* number formatters by "locale|skeleton" */
#define NFCACHE 64
static struct { char *key; UNumberFormatter *nf; } g_nf[NFCACHE];
static int g_nnf;
static UNumberFormatter *nf_get(const char *locale, const char *skeleton)
{
    size_t kl = strlen(locale) + strlen(skeleton) + 2;
    char *key = (char *)malloc(kl);
    if (!key) return NULL;
    snprintf(key, kl, "%s|%s", locale, skeleton);
    for (int i = 0; i < g_nnf; i++) if (!strcmp(g_nf[i].key, key)) { free(key); return g_nf[i].nf; }
    int cap = (int)strlen(skeleton) + 8;
    UChar *sk = (UChar *)malloc(sizeof(UChar) * (size_t)cap);
    if (!sk) { free(key); return NULL; }
    int sl = utf8_to_utf16(skeleton, sk, cap);
    UErrorCode e = 0;
    char perr[64] = { 0 };
    UNumberFormatter *nf = fmt.nfOpen(sk, sl, locale, perr, &e);
    free(sk);
    if (U_FAILURE(e) || !nf) { free(key); return NULL; }
    if (g_nnf == NFCACHE) { free(g_nf[0].key); fmt.nfClose(g_nf[0].nf); memmove(g_nf, g_nf + 1, sizeof g_nf[0] * (NFCACHE - 1)); g_nnf--; }
    g_nf[g_nnf].key = key; g_nf[g_nnf++].nf = nf;
    return nf;
}
/* numFormat(locale, skeleton, value: number | decimal string) -> [string, spans...] or null (bad skeleton) */
static GCValue js_num_format(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 3 || !fmt_load()) return JS_NULL;
    const char *loc = JS_ToCString(ctx, argv[0]), *sk = JS_ToCString(ctx, argv[1]);
    if (!loc || !sk) return JS_NULL;
    UNumberFormatter *nf = nf_get(loc, sk);
    if (!nf) return JS_NULL;
    UErrorCode e = 0;
    UFormattedNumber *r = fmt.nfOpenResult(&e);
    if (U_FAILURE(e) || !r) return JS_NULL;
    if (JS_IsString(argv[2])) {
        size_t dl = 0;
        const char *d = JS_ToCStringLen(ctx, &dl, argv[2]);
        fmt.nfDecimal(nf, d, (int32_t)dl, r, &e);
    } else {
        double v = 0;
        JS_ToFloat64(ctx, &v, argv[2]);
        fmt.nfDouble(nf, v, r, &e);
    }
    GCValue out = JS_NULL;
    if (!U_FAILURE(e)) { const UFormattedValue *fv = fmt.nfAsValue(r, &e); if (!U_FAILURE(e)) out = fv_to_js(ctx, fv); }
    fmt.nfCloseResult(r);
    return out;
}
/* numRangeFormat(locale, skeleton, a, b: decimal strings) */
static GCValue js_num_range(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 4 || !fmt_load()) return JS_NULL;
    const char *loc = JS_ToCString(ctx, argv[0]), *sk = JS_ToCString(ctx, argv[1]);
    size_t al = 0, bl = 0;
    const char *a = JS_ToCStringLen(ctx, &al, argv[2]), *b = JS_ToCStringLen(ctx, &bl, argv[3]);
    if (!loc || !sk || !a || !b) return JS_NULL;
    int cap = (int)strlen(sk) + 8;
    UChar *s16 = (UChar *)malloc(sizeof(UChar) * (size_t)cap);
    if (!s16) return JS_NULL;
    int sl = utf8_to_utf16(sk, s16, cap);
    UErrorCode e = 0;
    char perr[64] = { 0 };
    /* (UNUM_RANGE_COLLAPSE_AUTO, UNUM_IDENTITY_FALLBACK_APPROXIMATELY) */
    UNumberRangeFormatter *nr = fmt.nrOpen(s16, sl, 0, 2, loc, perr, &e);
    free(s16);
    if (U_FAILURE(e) || !nr) return JS_NULL;
    UFormattedNumberRange *r = fmt.nrOpenResult(&e);
    GCValue out = JS_NULL;
    if (!U_FAILURE(e) && r) {
        fmt.nrDecimal(nr, a, (int32_t)al, b, (int32_t)bl, r, &e);
        if (!U_FAILURE(e)) { const UFormattedValue *fv = fmt.nrAsValue(r, &e); if (!U_FAILURE(e)) out = fv_to_js(ctx, fv); }
        fmt.nrCloseResult(r);
    }
    fmt.nrClose(nr);
    return out;
}
/* pluralSelect(locale, type 0 cardinal | 1 ordinal, skeleton, value) */
static GCValue js_plural_select(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 4 || !fmt_load()) return JS_NULL;
    const char *loc = JS_ToCString(ctx, argv[0]), *sk = JS_ToCString(ctx, argv[2]);
    int32_t type = 0;
    JS_ToInt32(ctx, &type, argv[1]);
    if (!loc || !sk) return JS_NULL;
    UNumberFormatter *nf = nf_get(loc, sk);
    if (!nf) return JS_NULL;
    UErrorCode e = 0;
    UPluralRules *pr = fmt.prOpen(loc, type, &e);
    if (U_FAILURE(e) || !pr) return JS_NULL;
    UFormattedNumber *r = fmt.nfOpenResult(&e);
    GCValue out = JS_NULL;
    if (!U_FAILURE(e) && r) {
        if (JS_IsString(argv[3])) { size_t dl = 0; const char *d = JS_ToCStringLen(ctx, &dl, argv[3]); fmt.nfDecimal(nf, d, (int32_t)dl, r, &e); }
        else { double v = 0; JS_ToFloat64(ctx, &v, argv[3]); fmt.nfDouble(nf, v, r, &e); }
        UChar kw[32];
        int32_t kl = U_FAILURE(e) ? 0 : fmt.prSelectFormatted(pr, r, kw, 32, &e);
        if (!U_FAILURE(e) && kl > 0) out = new_string16(ctx, kw, kl);
        fmt.nfCloseResult(r);
    }
    fmt.prClose(pr);
    return out;
}
/* pluralCategories(locale, type) */
static GCValue js_plural_categories(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 2 || !fmt_load()) return JS_NULL;
    const char *loc = JS_ToCString(ctx, argv[0]);
    int32_t type = 0;
    JS_ToInt32(ctx, &type, argv[1]);
    UErrorCode e = 0;
    UPluralRules *pr = fmt.prOpen(loc, type, &e);
    if (U_FAILURE(e) || !pr) return JS_NULL;
    UEnumeration *en = fmt.prKeywords(pr, &e);
    GCValue arr = JS_NewArray(ctx);
    uint32_t n = 0;
    if (!U_FAILURE(e) && en) {
        for (;;) { int32_t l = 0; e = 0; const char *k = icu.enumNext(en, &l, &e); if (!k || U_FAILURE(e)) break; JS_SetPropertyUint32(ctx, arr, n++, JS_NewString(ctx, k)); }
        icu.enumClose(en);
    }
    fmt.prClose(pr);
    return arr;
}

/* ---- dates: patterns, formatting with fields, intervals ---- */
typedef void UDateTimePatternGenerator;
typedef void UDateFormat;
typedef void UDateIntervalFormat;
typedef void UFormattedDateInterval;
typedef void UFieldPositionIterator;
static struct {
    int tried, ok;
    UDateTimePatternGenerator *(*pgOpen)(const char *, UErrorCode *);
    void (*pgClose)(UDateTimePatternGenerator *);
    int32_t (*pgBest)(UDateTimePatternGenerator *, const UChar *, int32_t, int, UChar *, int32_t, UErrorCode *);
    int (*pgHourCycle)(const UDateTimePatternGenerator *, UErrorCode *);
    UDateFormat *(*dfOpen)(int, int, const char *, const UChar *, int32_t, const UChar *, int32_t, UErrorCode *);
    void (*dfClose)(UDateFormat *);
    int32_t (*dfToPattern)(const UDateFormat *, signed char, UChar *, int32_t, UErrorCode *);
    void (*dfSetCalendar)(UDateFormat *, const UCalendar *);
    int32_t (*dfFormatFields)(const UDateFormat *, UDate, UChar *, int32_t, UFieldPositionIterator *, UErrorCode *);
    UFieldPositionIterator *(*fpOpen)(UErrorCode *);
    void (*fpClose)(UFieldPositionIterator *);
    int32_t (*fpNext)(UFieldPositionIterator *, int32_t *, int32_t *);
    UDateIntervalFormat *(*ivOpen)(const char *, const UChar *, int32_t, const UChar *, int32_t, UErrorCode *);
    void (*ivClose)(UDateIntervalFormat *);
    UFormattedDateInterval *(*ivOpenResult)(UErrorCode *);
    void (*ivCloseResult)(UFormattedDateInterval *);
    void (*ivFormat)(const UDateIntervalFormat *, UDate, UDate, UFormattedDateInterval *, UErrorCode *);
    const UFormattedValue *(*ivAsValue)(const UFormattedDateInterval *, UErrorCode *);
} dt;
static int dt_load(void)
{
    if (dt.tried) return dt.ok;
    dt.tried = 1;
#ifdef _WIN32
    if (!fmt_load()) return 0;
    HMODULE m = GetModuleHandleA("icu.dll");
#define SYM(f, n) if (!(*(FARPROC *)&dt.f = GetProcAddress(m, n))) return 0
    SYM(pgOpen, "udatpg_open"); SYM(pgClose, "udatpg_close"); SYM(pgBest, "udatpg_getBestPatternWithOptions"); SYM(pgHourCycle, "udatpg_getDefaultHourCycle");
    SYM(dfOpen, "udat_open"); SYM(dfClose, "udat_close"); SYM(dfToPattern, "udat_toPattern"); SYM(dfSetCalendar, "udat_setCalendar");
    SYM(dfFormatFields, "udat_formatForFields"); SYM(fpOpen, "ufieldpositer_open"); SYM(fpClose, "ufieldpositer_close"); SYM(fpNext, "ufieldpositer_next");
    SYM(ivOpen, "udtitvfmt_open"); SYM(ivClose, "udtitvfmt_close"); SYM(ivOpenResult, "udtitvfmt_openResult"); SYM(ivCloseResult, "udtitvfmt_closeResult");
    SYM(ivFormat, "udtitvfmt_formatToResult"); SYM(ivAsValue, "udtitvfmt_resultAsValue");
#undef SYM
    dt.ok = 1;
#endif
    return dt.ok;
}
static UDateTimePatternGenerator *pg_get(const char *locale)
{
    static char keys[16][96];
    static UDateTimePatternGenerator *gens[16];
    static int n;
    for (int i = 0; i < n; i++) if (!strcmp(keys[i], locale)) return gens[i];
    UErrorCode e = 0;
    UDateTimePatternGenerator *g = dt.pgOpen(locale, &e);
    if (U_FAILURE(e) || !g) return NULL;
    if (n == 16) { dt.pgClose(gens[0]); memmove(keys, keys + 1, sizeof keys[0] * 15); memmove(gens, gens + 1, sizeof gens[0] * 15); n--; }
    snprintf(keys[n], sizeof keys[0], "%s", locale);
    gens[n++] = g;
    return g;
}
/* dtPattern(locale, skeleton | null, dateStyle, timeStyle): the best pattern (UDAT styles: 0 full .. 3 short, -1 none) */
static GCValue js_dt_pattern(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 1 || !dt_load()) return JS_NULL;
    const char *loc = JS_ToCString(ctx, argv[0]);
    if (!loc) return JS_NULL;
    UChar out[256];
    UErrorCode e = 0;
    int32_t n = 0;
    if (argc >= 4 && !JS_IsNull(argv[2])) {
        int32_t ds = -1, ts = -1;
        JS_ToInt32(ctx, &ds, argv[2]); JS_ToInt32(ctx, &ts, argv[3]);
        UDateFormat *f = dt.dfOpen(ts, ds, loc, NULL, 0, NULL, 0, &e);
        if (U_FAILURE(e) || !f) return JS_NULL;
        n = dt.dfToPattern(f, 0, out, 256, &e);
        dt.dfClose(f);
    } else {
        const char *sk = argc > 1 ? JS_ToCString(ctx, argv[1]) : NULL;
        UDateTimePatternGenerator *g = pg_get(loc);
        if (!sk || !g) return JS_NULL;
        UChar s16[128];
        int sl = utf8_to_utf16(sk, s16, 128);
        /* (UDATPG_MATCH_HOUR_FIELD_LENGTH | MINUTE | SECOND: keep the requested lengths) */
        n = dt.pgBest(g, s16, sl, (1 << 11) | (1 << 12) | (1 << 13), out, 256, &e);
    }
    if (U_FAILURE(e) || n <= 0) return JS_NULL;
    return new_string16(ctx, out, n);
}
static GCValue js_dt_hour_cycle(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 1 || !dt_load()) return JS_NULL;
    const char *loc = JS_ToCString(ctx, argv[0]);
    UDateTimePatternGenerator *g = loc ? pg_get(loc) : NULL;
    if (!g) return JS_NULL;
    UErrorCode e = 0;
    int hc = dt.pgHourCycle(g, &e);
    if (U_FAILURE(e)) return JS_NULL;
    static const char *names[] = { "h11", "h12", "h23", "h24" };
    return hc >= 0 && hc < 4 ? JS_NewString(ctx, names[hc]) : JS_NULL;
}
/* dtFormat(locale (with -u-ca/-nu), pattern, timeZone, ms) -> [string, 1, field, start, limit, ...] */
static GCValue js_dt_format(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 4 || !dt_load()) return JS_NULL;
    const char *loc = JS_ToCString(ctx, argv[0]), *pat = JS_ToCString(ctx, argv[1]), *tz = JS_ToCString(ctx, argv[2]);
    double ms = 0;
    if (!loc || !pat || !tz || JS_ToFloat64(ctx, &ms, argv[3])) return JS_NULL;
    UChar p16[512], z16[96];
    UErrorCode e = 0;
    /* (the formatters last used, by locale, pattern and zone: opening one, its
     * calendar with it, was most of a call; a page formats the same few) */
    enum { DT_FMT_CACHE = 8 };
    static struct { char *key; UDateFormat *f; } cache[DT_FMT_CACHE];
    static int cache_next;
    size_t kl = strlen(loc) + strlen(pat) + strlen(tz) + 3;
    char *key = (char *)malloc(kl);
    if (key) snprintf(key, kl, "%s\x01%s\x01%s", loc, pat, tz);
    UDateFormat *f = NULL;
    for (int i = 0; key && i < DT_FMT_CACHE; i++)
        if (cache[i].key && !strcmp(cache[i].key, key)) { f = cache[i].f; break; }
    if (f) free(key);
    else {
        int pl = utf8_to_utf16(pat, p16, 512), zl = widen(tz, z16, 96);
        f = dt.dfOpen(-2, -2, loc, z16, zl, p16, pl, &e);
        if (U_FAILURE(e) || !f) { free(key); return JS_NULL; }
        /* (a proleptic Gregorian calendar: no Julian dates before 1582) */
        UCalendar *c = icu.open(z16, zl, loc, 0, &e);
        if (!U_FAILURE(e) && c) { icu.setGregorianChange(c, -8.64e15, &e); dt.dfSetCalendar(f, c); icu.close(c); }
        if (key) {
            if (cache[cache_next].f) dt.dfClose(cache[cache_next].f);
            free(cache[cache_next].key);
            cache[cache_next].key = key;
            cache[cache_next].f = f;
            cache_next = (cache_next + 1) % DT_FMT_CACHE;
        }
    }
    e = 0;
    UFieldPositionIterator *it = dt.fpOpen(&e);
    UChar buf[512];
    int32_t n = dt.dfFormatFields(f, ms, buf, 512, it, &e);
    GCValue arr = JS_NULL;
    if (!U_FAILURE(e) && n >= 0) {
        arr = JS_NewArray(ctx);
        uint32_t k = 0;
        JS_SetPropertyUint32(ctx, arr, k++, new_string16(ctx, buf, n));
        for (;;) {
            int32_t a = 0, b = 0, fld = dt.fpNext(it, &a, &b);
            if (fld < 0) break;
            JS_SetPropertyUint32(ctx, arr, k++, JS_NewInt32(ctx, 1));
            JS_SetPropertyUint32(ctx, arr, k++, JS_NewInt32(ctx, fld));
            JS_SetPropertyUint32(ctx, arr, k++, JS_NewInt32(ctx, a));
            JS_SetPropertyUint32(ctx, arr, k++, JS_NewInt32(ctx, b));
        }
    }
    if (it) dt.fpClose(it);
    {
        bool kept_ = false;
        for (int i = 0; i < DT_FMT_CACHE; i++) if (cache[i].f == f) kept_ = true;
        if (!kept_) dt.dfClose(f);
    }
    return arr;
}
/* dtInterval(locale, skeleton, timeZone, ms1, ms2) -> [string, category, field, start, limit, ...] */
static GCValue js_dt_interval(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 5 || !dt_load()) return JS_NULL;
    const char *loc = JS_ToCString(ctx, argv[0]), *sk = JS_ToCString(ctx, argv[1]), *tz = JS_ToCString(ctx, argv[2]);
    double a = 0, b = 0;
    if (!loc || !sk || !tz || JS_ToFloat64(ctx, &a, argv[3]) || JS_ToFloat64(ctx, &b, argv[4])) return JS_NULL;
    UChar s16[256], z16[96];
    int sl = utf8_to_utf16(sk, s16, 256), zl = widen(tz, z16, 96);
    UErrorCode e = 0;
    UDateIntervalFormat *f = dt.ivOpen(loc, s16, sl, z16, zl, &e);
    if (U_FAILURE(e) || !f) return JS_NULL;
    UFormattedDateInterval *r = dt.ivOpenResult(&e);
    GCValue out = JS_NULL;
    if (!U_FAILURE(e) && r) {
        dt.ivFormat(f, a, b, r, &e);
        if (!U_FAILURE(e)) { const UFormattedValue *fv = dt.ivAsValue(r, &e); if (!U_FAILURE(e)) out = fv_to_js(ctx, fv); }
        dt.ivCloseResult(r);
    }
    dt.ivClose(f);
    return out;
}

/* ---- locales: canonical BCP 47 tags, likely subtags ---- */
static struct {
    int tried, ok;
    int32_t (*forTag)(const char *, char *, int32_t, int32_t *, UErrorCode *);
    int32_t (*toTag)(const char *, char *, int32_t, signed char, UErrorCode *);
    int32_t (*canonicalize)(const char *, char *, int32_t, UErrorCode *);
    int32_t (*addLikely)(const char *, char *, int32_t, UErrorCode *);
    int32_t (*minimize)(const char *, char *, int32_t, UErrorCode *);
} lc;
static int lc_load(void)
{
    if (lc.tried) return lc.ok;
    lc.tried = 1;
#ifdef _WIN32
    if (!icu_load()) return 0;
    HMODULE m = GetModuleHandleA("icu.dll");
#define SYM(f, n) if (!(*(FARPROC *)&lc.f = GetProcAddress(m, n))) return 0
    SYM(forTag, "uloc_forLanguageTag"); SYM(toTag, "uloc_toLanguageTag"); SYM(canonicalize, "uloc_canonicalize");
    SYM(addLikely, "uloc_addLikelySubtags"); SYM(minimize, "uloc_minimizeSubtags");
#undef SYM
    lc.ok = 1;
#endif
    return lc.ok;
}
/* locTag(tag, op): op 0 canonicalize, 1 add likely subtags, 2 minimize; a BCP 47 tag, or null if ICU can't parse all of tag */
static GCValue js_loc_tag(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 2 || !lc_load()) return JS_NULL;
    size_t len = 0;
    const char *tag = JS_ToCStringLen(ctx, &len, argv[0]);
    int32_t op = 0;
    JS_ToInt32(ctx, &op, argv[1]);
    if (!tag) return JS_NULL;
    char id[256], id2[256], out[256];
    int32_t parsed = 0;
    UErrorCode e = 0;
    lc.forTag(tag, id, 256, &parsed, &e);
    if (U_FAILURE(e) || parsed != (int32_t)len) return JS_NULL;
    e = 0;
    lc.canonicalize(id, id2, 256, &e);
    if (U_FAILURE(e)) return JS_NULL;
    const char *src = id2;
    if (op == 1) { e = 0; lc.addLikely(id2, id, 256, &e); if (U_FAILURE(e)) return JS_NULL; src = id; }
    else if (op == 2) { e = 0; lc.minimize(id2, id, 256, &e); if (U_FAILURE(e)) return JS_NULL; src = id; }
    e = 0;
    int32_t n = lc.toTag(src, out, 256, 1, &e);
    if (U_FAILURE(e) || n <= 0) return JS_NULL;
    return JS_NewStringLen(ctx, out, (size_t)n);
}

/* locInfo(tag, what): 'calendars' | 'collations' | 'numberingSystem' | 'timeZones' (tag = region) | 'rtl' | 'week' */
static GCValue enum_to_array(JSContextHandle ctx, UEnumeration *en)
{
    GCValue arr = JS_NewArray(ctx);
    uint32_t n = 0;
    if (!en) return arr;
    for (;;) { int32_t l = 0; UErrorCode e = 0; const char *k = icu.enumNext(en, &l, &e); if (!k || U_FAILURE(e)) break; JS_SetPropertyUint32(ctx, arr, n++, JS_NewString(ctx, k)); }
    icu.enumClose(en);
    return arr;
}
static GCValue js_loc_info(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 2 || !icu_load()) return JS_NULL;
    const char *tag = JS_ToCString(ctx, argv[0]), *what = JS_ToCString(ctx, argv[1]);
    if (!tag || !what) return JS_NULL;
#ifdef _WIN32
    HMODULE m = GetModuleHandleA("icu.dll");
    char id[256];
    int32_t parsed = 0;
    UErrorCode e = 0;
    if (strcmp(what, "timeZones") && lc_load()) lc.forTag(tag, id, 256, &parsed, &e);
    else snprintf(id, sizeof id, "%s", tag);
    e = 0;
    if (!strcmp(what, "calendars")) {
        UEnumeration *(*f)(const char *, const char *, signed char, UErrorCode *) = (void *)GetProcAddress(m, "ucal_getKeywordValuesForLocale");
        return f ? enum_to_array(ctx, f("calendar", id, 1, &e)) : JS_NULL;
    }
    if (!strcmp(what, "collations")) {
        UEnumeration *(*f)(const char *, const char *, signed char, UErrorCode *) = (void *)GetProcAddress(m, "ucol_getKeywordValuesForLocale");
        return f ? enum_to_array(ctx, f("collation", id, 1, &e)) : JS_NULL;
    }
    if (!strcmp(what, "timeZones")) {
        UEnumeration *(*f)(const char *, UErrorCode *) = (void *)GetProcAddress(m, "ucal_openCountryTimeZones");
        return f ? enum_to_array(ctx, f(tag, &e)) : JS_NULL;
    }
    if (!strcmp(what, "numberingSystem")) {
        void *(*open)(const char *, UErrorCode *) = (void *)GetProcAddress(m, "unumsys_open");
        const char *(*name)(const void *) = (void *)GetProcAddress(m, "unumsys_getName");
        void (*close)(void *) = (void *)GetProcAddress(m, "unumsys_close");
        if (!open || !name || !close) return JS_NULL;
        void *ns = open(id, &e);
        if (U_FAILURE(e) || !ns) return JS_NULL;
        GCValue r = JS_NewString(ctx, name(ns));
        close(ns);
        return r;
    }
    if (!strcmp(what, "available")) {
        int32_t (*count)(void) = (void *)GetProcAddress(m, "uloc_countAvailable");
        const char *(*get)(int32_t) = (void *)GetProcAddress(m, "uloc_getAvailable");
        if (!count || !get) return JS_NULL;
        GCValue arr = JS_NewArray(ctx);
        int32_t n = count();
        for (int32_t i = 0; i < n; i++) {
            char b[96];
            snprintf(b, sizeof b, "%s", get(i));
            for (char *q = b; *q; q++) if (*q == '_') *q = '-';
            JS_SetPropertyUint32(ctx, arr, (uint32_t)i, JS_NewString(ctx, b));
        }
        return arr;
    }
    if (!strcmp(what, "rtl")) {
        signed char (*f)(const char *) = (void *)GetProcAddress(m, "uloc_isRightToLeft");
        return f ? JS_NewBool(ctx, f(id) != 0) : JS_NULL;
    }
    if (!strcmp(what, "week")) {
        /* [firstDay (1 Monday .. 7 Sunday), minimalDays, weekend days...] */
        int32_t (*getAttr)(const UCalendar *, int) = (void *)GetProcAddress(m, "ucal_getAttribute");
        int (*dayType)(const UCalendar *, int, UErrorCode *) = (void *)GetProcAddress(m, "ucal_getDayOfWeekType");
        if (!getAttr || !dayType) return JS_NULL;
        UChar z[8];
        int zl = widen("UTC", z, 8);
        UCalendar *c = icu.open(z, zl, id, 1, &e);
        if (U_FAILURE(e) || !c) return JS_NULL;
        GCValue arr = JS_NewArray(ctx);
        int fd = getAttr(c, 1 /* UCAL_FIRST_DAY_OF_WEEK */), md = getAttr(c, 2 /* UCAL_MINIMAL_DAYS_IN_FIRST_WEEK */);
        JS_SetPropertyUint32(ctx, arr, 0, JS_NewInt32(ctx, fd == 1 ? 7 : fd - 1));
        JS_SetPropertyUint32(ctx, arr, 1, JS_NewInt32(ctx, md));
        uint32_t n = 2;
        for (int d = 1; d <= 7; d++) {
            e = 0;
            int t = dayType(c, d, &e);
            if (!U_FAILURE(e) && t != 0 /* UCAL_WEEKDAY */) JS_SetPropertyUint32(ctx, arr, n++, JS_NewInt32(ctx, d == 1 ? 7 : d - 1));
        }
        icu.close(c);
        return arr;
    }
#endif
    return JS_NULL;
}

/* rtFormat(locale, width 0 long | 1 short | 2 narrow, auto 0|1, value, unit 0 year .. 7 second) -> [string, spans...] */
static GCValue js_rt_format(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 5 || !fmt_load()) return JS_NULL;
#ifdef _WIN32
    HMODULE m = GetModuleHandleA("icu.dll");
    void *(*open)(const char *, void *, int, int, UErrorCode *) = (void *)GetProcAddress(m, "ureldatefmt_open");
    void (*close)(void *) = (void *)GetProcAddress(m, "ureldatefmt_close");
    void *(*openRes)(UErrorCode *) = (void *)GetProcAddress(m, "ureldatefmt_openResult");
    void (*closeRes)(void *) = (void *)GetProcAddress(m, "ureldatefmt_closeResult");
    void (*fmtNum)(const void *, double, int, void *, UErrorCode *) = (void *)GetProcAddress(m, "ureldatefmt_formatNumericToResult");
    void (*fmtAuto)(const void *, double, int, void *, UErrorCode *) = (void *)GetProcAddress(m, "ureldatefmt_formatToResult");
    const UFormattedValue *(*asValue)(const void *, UErrorCode *) = (void *)GetProcAddress(m, "ureldatefmt_resultAsValue");
    if (!open || !close || !openRes || !closeRes || !fmtNum || !fmtAuto || !asValue) return JS_NULL;
    const char *loc = JS_ToCString(ctx, argv[0]);
    int32_t width = 0, isAuto = 0, unit = 0;
    double v = 0;
    JS_ToInt32(ctx, &width, argv[1]); JS_ToInt32(ctx, &isAuto, argv[2]); JS_ToFloat64(ctx, &v, argv[3]); JS_ToInt32(ctx, &unit, argv[4]);
    UErrorCode e = 0;
    void *f = open(loc, NULL, width, 256 /* UDISPCTX_CAPITALIZATION_NONE */, &e);
    if (U_FAILURE(e) || !f) return JS_NULL;
    void *r = openRes(&e);
    GCValue out = JS_NULL;
    if (!U_FAILURE(e) && r) {
        (isAuto ? fmtAuto : fmtNum)(f, v, unit, r, &e);
        if (!U_FAILURE(e)) { const UFormattedValue *fv = asValue(r, &e); if (!U_FAILURE(e)) out = fv_to_js(ctx, fv); }
        closeRes(r);
    }
    close(f);
    return out;
#else
    return JS_NULL;
#endif
}
/* listFormat(locale, type 0 and | 1 or | 2 unit, width 0 wide | 1 short | 2 narrow, [strings]) -> [string, spans...] */
static GCValue js_list_format(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 4 || !fmt_load()) return JS_NULL;
#ifdef _WIN32
    HMODULE m = GetModuleHandleA("icu.dll");
    void *(*open)(const char *, int, int, UErrorCode *) = (void *)GetProcAddress(m, "ulistfmt_openForType");
    void (*close)(void *) = (void *)GetProcAddress(m, "ulistfmt_close");
    void *(*openRes)(UErrorCode *) = (void *)GetProcAddress(m, "ulistfmt_openResult");
    void (*closeRes)(void *) = (void *)GetProcAddress(m, "ulistfmt_closeResult");
    void (*fmtStr)(const void *, const UChar *const *, const int32_t *, int32_t, void *, UErrorCode *) = (void *)GetProcAddress(m, "ulistfmt_formatStringsToResult");
    const UFormattedValue *(*asValue)(const void *, UErrorCode *) = (void *)GetProcAddress(m, "ulistfmt_resultAsValue");
    if (!open || !close || !openRes || !closeRes || !fmtStr || !asValue) return JS_NULL;
    const char *loc = JS_ToCString(ctx, argv[0]);
    int32_t type = 0, width = 0, n = 0;
    JS_ToInt32(ctx, &type, argv[1]); JS_ToInt32(ctx, &width, argv[2]);
    GCValue lenv = JS_GetPropertyStr(ctx, argv[3], "length");
    JS_ToInt32(ctx, &n, lenv);
    if (n < 0 || n > 100000) return JS_NULL;
    UChar **strs = (UChar **)calloc((size_t)n + 1, sizeof(UChar *));
    int32_t *lens = (int32_t *)calloc((size_t)n + 1, sizeof(int32_t));
    GCValue out = JS_NULL;
    if (!strs || !lens) goto done;
    for (int32_t i = 0; i < n; i++) {
        GCValue item = JS_GetPropertyUint32(ctx, argv[3], (uint32_t)i);
        size_t sl = 0;
        const char *s8 = JS_ToCStringLen(ctx, &sl, item);
        if (!s8) goto done;
        strs[i] = (UChar *)malloc(sizeof(UChar) * (sl + 2));
        if (!strs[i]) goto done;
        lens[i] = utf8_to_utf16(s8, strs[i], (int)sl + 2);
    }
    UErrorCode e = 0;
    void *f = open(loc, type, width, &e);
    if (U_FAILURE(e) || !f) goto done;
    void *r = openRes(&e);
    if (!U_FAILURE(e) && r) {
        fmtStr(f, (const UChar *const *)strs, lens, n, r, &e);
        if (!U_FAILURE(e)) { const UFormattedValue *fv = asValue(r, &e); if (!U_FAILURE(e)) out = fv_to_js(ctx, fv); }
        closeRes(r);
    }
    close(f);
 done:
    if (strs) { for (int32_t i = 0; i < n; i++) free(strs[i]); free(strs); }
    free(lens);
    return out;
#else
    return JS_NULL;
#endif
}

/* ---- collation: Intl.Collator and String.prototype.localeCompare over ICU's collator, as Chrome's ----
 * collOpen(locale, sensitivity, numeric, caseFirst, ignorePunctuation): a collator's number (or -1 without
 * ICU); coll(n, a, b): -1, 0 or 1.  intl.js compared in script before, normalizing both strings and testing
 * regular expressions per character: ~4.6 us a call, and cnn.com sorts a 918-item list with localeCompare
 * over and over at its load (40 s of a minute's main thread).  The collators are per thread (an ICU
 * collator is not shared across threads without a clone): workers run on their own. */
typedef void UCollator;
static struct {
    int tried, ok;
    UCollator *(*open)(const char *, UErrorCode *);
    void (*setAttr)(UCollator *, int, int, UErrorCode *);
    int (*collUtf8)(const UCollator *, const char *, int32_t, const char *, int32_t, UErrorCode *);
} co;
static int co_load(void)
{
    if (co.tried) return co.ok;
    co.tried = 1;
#ifdef _WIN32
    { const char *ev = getenv("CYBER_ICU_COLLATE"); if (ev && ev[0] == '0') return 0; }
    if (!icu_load()) return 0;
    HMODULE m = GetModuleHandleA("icu.dll");
#define SYM(f, n) if (!(*(FARPROC *)&co.f = GetProcAddress(m, n))) return 0
    SYM(open, "ucol_open"); SYM(setAttr, "ucol_setAttribute"); SYM(collUtf8, "ucol_strcollUTF8");
#undef SYM
    co.ok = 1;
#endif
    return co.ok;
}
enum { UCOL_ALTERNATE_HANDLING = 1, UCOL_CASE_FIRST = 2, UCOL_CASE_LEVEL = 3, UCOL_NORMALIZATION_MODE = 4, UCOL_STRENGTH = 5,
       UCOL_NUMERIC_COLLATION = 7 };
enum { UCOL_PRIMARY = 0, UCOL_SECONDARY = 1, UCOL_TERTIARY = 2, UCOL_OFF = 16, UCOL_ON = 17, UCOL_SHIFTED = 20, UCOL_NON_IGNORABLE = 21,
       UCOL_LOWER_FIRST = 24, UCOL_UPPER_FIRST = 25 };
#define NCOLL 32
static __thread struct { char key[160]; UCollator *c; } g_coll[NCOLL];
static __thread int g_ncoll;
static GCValue js_coll_open(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (!co_load()) return JS_NewInt32(ctx, -1);
    const char *tag = arg_str(ctx, argc, argv, 0), *sens = arg_str(ctx, argc, argv, 1), *cf = arg_str(ctx, argc, argv, 3);
    int numeric = argc > 2 && JS_ToBool(ctx, argv[2]), ignp = argc > 4 && JS_ToBool(ctx, argv[4]);
    char key[160];
    snprintf(key, sizeof key, "%s|%s|%d|%s|%d", tag ? tag : "", sens ? sens : "", numeric, cf ? cf : "", ignp);
    int found = -1;
    for (int i = 0; i < g_ncoll; i++) if (!strcmp(g_coll[i].key, key)) { found = i; break; }
    if (found < 0 && g_ncoll < NCOLL) {
        char id[256] = "";
        int32_t parsed = 0;
        UErrorCode e = 0;
        if (tag && tag[0] && lc_load()) lc.forTag(tag, id, 256, &parsed, &e);
        if (U_FAILURE(e)) id[0] = 0;
        e = 0;
        UCollator *c = co.open(id, &e);
        if (c && !U_FAILURE(e)) {
            /* (ECMA-402 10.1.1 sensitivity: base primary, accent secondary, case primary + case level,
             * variant tertiary) */
            int st = UCOL_TERTIARY, cl = UCOL_OFF;
            if (sens && !strcmp(sens, "base")) st = UCOL_PRIMARY;
            else if (sens && !strcmp(sens, "accent")) st = UCOL_SECONDARY;
            else if (sens && !strcmp(sens, "case")) { st = UCOL_PRIMARY; cl = UCOL_ON; }
            e = 0; co.setAttr(c, UCOL_STRENGTH, st, &e);
            e = 0; co.setAttr(c, UCOL_CASE_LEVEL, cl, &e);
            e = 0; co.setAttr(c, UCOL_NUMERIC_COLLATION, numeric ? UCOL_ON : UCOL_OFF, &e);
            if (cf && !strcmp(cf, "upper")) { e = 0; co.setAttr(c, UCOL_CASE_FIRST, UCOL_UPPER_FIRST, &e); }
            else if (cf && !strcmp(cf, "lower")) { e = 0; co.setAttr(c, UCOL_CASE_FIRST, UCOL_LOWER_FIRST, &e); }
            e = 0; co.setAttr(c, UCOL_ALTERNATE_HANDLING, ignp ? UCOL_SHIFTED : UCOL_NON_IGNORABLE, &e);
            /* (canonically equivalent strings compare equal, as V8 sets it) */
            e = 0; co.setAttr(c, UCOL_NORMALIZATION_MODE, UCOL_ON, &e);
            snprintf(g_coll[g_ncoll].key, sizeof g_coll[0].key, "%s", key);
            g_coll[g_ncoll].c = c;
            found = g_ncoll++;
        }
    }
    return JS_NewInt32(ctx, found);
}
static GCValue js_coll(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    int32_t n = -1;
    if (argc < 3 || JS_ToInt32(ctx, &n, argv[0]) || n < 0 || n >= g_ncoll) return JS_NULL;
    size_t la = 0, lb = 0;
    const char *a = JS_ToCStringLen(ctx, &la, argv[1]);
    if (!a) return JS_EXCEPTION;
    const char *b = JS_ToCStringLen(ctx, &lb, argv[2]);
    if (!b) return JS_EXCEPTION;
    UErrorCode e = 0;
    int r = co.collUtf8(g_coll[n].c, a, (int32_t)la, b, (int32_t)lb, &e);
    if (U_FAILURE(e)) return JS_NULL;
    return JS_NewInt32(ctx, r < 0 ? -1 : r > 0 ? 1 : 0);
}

/* String.prototype.localeCompare with no locales and no options (what pages call: cnn.com sorts 15 million
 * pairs of date strings at its load), in C.  Printable ASCII is compared by tables read from ICU's own
 * collator once (each such character is one collation element in the root order: primary weights over the
 * whole string, then tertiary, case), as V8's fast path does; other strings go to that collator.  With
 * locales or options: intl.js's own (func_data[0]).  CYBER_LC_FAST=0: tables off (ICU for all). */
static __thread int g_lc_ready;   /* 0 not tried, 1 ok, -1 none */
static __thread int g_lc_coll = -1;
static __thread uint8_t g_lc_p[128], g_lc_t[128];
static int lc_tables(JSContextHandle ctx)
{
    if (g_lc_ready) return g_lc_ready > 0;
    g_lc_ready = -1;
    GCValue a[5] = { JS_NewString(ctx, "en-US"), JS_NewString(ctx, "variant"), JS_FALSE, JS_NewString(ctx, "false"), JS_FALSE };
    int32_t id = -1;
    JS_ToInt32(ctx, &id, js_coll_open(ctx, JS_UNDEFINED, 5, a));
    if (id < 0) return 0;
    g_lc_coll = id;
    a[1] = JS_NewString(ctx, "base");
    int32_t pid = -1;
    JS_ToInt32(ctx, &pid, js_coll_open(ctx, JS_UNDEFINED, 5, a));
    const char *fe = getenv("CYBER_LC_FAST");
    if (pid >= 0 && !(fe && fe[0] == '0')) {
        UCollator *full = g_coll[id].c, *prim = g_coll[pid].c;
        for (int c = 0x20; c < 0x7F; c++) {
            int p = 0, t = 0;
            char sc = (char)c;
            for (int d = 0x20; d < 0x7F; d++) {
                char sd = (char)d;
                UErrorCode er = 0;
                int rp = co.collUtf8(prim, &sd, 1, &sc, 1, &er);
                if (rp < 0) p++;
                else if (rp == 0) { er = 0; if (co.collUtf8(full, &sd, 1, &sc, 1, &er) < 0) t++; }
            }
            g_lc_p[c] = (uint8_t)(p + 1);   /* (0: not in the table) */
            g_lc_t[c] = (uint8_t)t;
        }
    }
    g_lc_ready = 1;
    return 1;
}
static int lc_ascii(const unsigned char *a, size_t la, const unsigned char *b, size_t lb, int *out)
{
    size_t n = la < lb ? la : lb, i;
    for (i = 0; i < n; i++) {
        uint8_t pa = a[i] < 128 ? g_lc_p[a[i]] : 0, pb = b[i] < 128 ? g_lc_p[b[i]] : 0;
        if (!pa || !pb) return 0;
        if (pa != pb) {
            /* (what follows can't reorder them, unless the next character is
             * outside the table: a combining mark composes with the one
             * before it, '<' + U+0338 is a different character) */
            if (i + 1 < la && (a[i + 1] >= 128 || !g_lc_p[a[i + 1]])) return 0;
            if (i + 1 < lb && (b[i + 1] >= 128 || !g_lc_p[b[i + 1]])) return 0;
            *out = pa < pb ? -1 : 1;
            return 1;
        }
    }
    for (size_t k = n; k < la; k++) if (a[k] >= 128 || !g_lc_p[a[k]]) return 0;
    for (size_t k = n; k < lb; k++) if (b[k] >= 128 || !g_lc_p[b[k]]) return 0;
    if (la != lb) { *out = la < lb ? -1 : 1; return 1; }
    for (i = 0; i < n; i++)
        if (g_lc_t[a[i]] != g_lc_t[b[i]]) { *out = g_lc_t[a[i]] < g_lc_t[b[i]] ? -1 : 1; return 1; }
    *out = 0;
    return 1;
}
static GCValue js_locale_compare(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv, int magic, GCValue *data)
{
    (void)magic;
    if ((argc > 1 && !JS_IsUndefined(argv[1])) || (argc > 2 && !JS_IsUndefined(argv[2])) || !lc_tables(ctx))
        return JS_Call(ctx, data[0], this_val, argc, argv);
    if (JS_IsUndefined(this_val) || JS_IsNull(this_val))
        return JS_ThrowTypeError(ctx, "String.prototype.localeCompare called on null or undefined");
    GCValue sa = JS_ToString(ctx, this_val);
    if (JS_IsException(sa)) return sa;
    GCValue sb = JS_ToString(ctx, argc > 0 ? argv[0] : JS_UNDEFINED);
    if (JS_IsException(sb)) return sb;
    size_t la = 0, lb = 0;
    int r = 0;
    /* (one-byte strings read in place: the whole of a long string isn't
     * scanned when the first characters decide) */
    const uint8_t *va, *vb;
    if (JS_StringLatin1View(ctx, sa, &va, &la) && JS_StringLatin1View(ctx, sb, &vb, &lb)) {
        if (la == lb && !memcmp(va, vb, la)) return JS_NewInt32(ctx, 0);
        if (g_lc_p[0x61] && lc_ascii(va, la, vb, lb, &r)) return JS_NewInt32(ctx, r);
    }
    const char *a = JS_ToCStringLen(ctx, &la, sa);
    if (!a) return JS_EXCEPTION;
    const char *b = JS_ToCStringLen(ctx, &lb, sb);
    if (!b) return JS_EXCEPTION;
    if (la == lb && !memcmp(a, b, la)) return JS_NewInt32(ctx, 0);
    if (g_lc_p[0x61] && lc_ascii((const unsigned char *)a, la, (const unsigned char *)b, lb, &r)) return JS_NewInt32(ctx, r);
    UErrorCode er = 0;
    r = co.collUtf8(g_coll[g_lc_coll].c, a, (int32_t)la, b, (int32_t)lb, &er);
    if (U_FAILURE(er)) return JS_Call(ctx, data[0], this_val, argc, argv);
    return JS_NewInt32(ctx, r < 0 ? -1 : r > 0 ? 1 : 0);
}
/* lcNative(fallback): the native localeCompare, or null without ICU's collator */
static GCValue js_lc_native(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0]) || !co_load()) return JS_NULL;
    return JS_NewCFunctionData(ctx, js_locale_compare, 1, 0, 1, argv);
}

/* __cyberUsingHelpers(obj): es_extras.js hands the engine its using-declaration helpers (then deletes this) */
static GCValue js_using_helpers(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    if (argc < 1 || !JS_IsObject(argv[0])) return JS_ThrowTypeError(ctx, "helpers must be an object");
    if (JS_SetUsingHelpers(ctx, argv[0]) < 0) return JS_EXCEPTION;
    return JS_UNDEFINED;
}
void using_api_install(JSContextHandle ctx, GCValue global)
{
    JS_SetPropertyStr(ctx, global, "__cyberUsingHelpers", JS_NewCFunction(ctx, js_using_helpers, "__cyberUsingHelpers", 1));
}

void icu_api_install(JSContextHandle ctx, GCValue global)
{
    GCValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "tzIds", JS_NewCFunction(ctx, js_tz_ids, "tzIds", 0));
    JS_SetPropertyStr(ctx, o, "tzCanonical", JS_NewCFunction(ctx, js_tz_canonical, "tzCanonical", 1));
    JS_SetPropertyStr(ctx, o, "tzOffset", JS_NewCFunction(ctx, js_tz_offset, "tzOffset", 2));
    JS_SetPropertyStr(ctx, o, "tzTransition", JS_NewCFunction(ctx, js_tz_transition, "tzTransition", 3));
    JS_SetPropertyStr(ctx, o, "calYear", JS_NewCFunction(ctx, js_cal_year, "calYear", 3));
    JS_SetPropertyStr(ctx, o, "tzVersion", JS_NewCFunction(ctx, js_tz_version, "tzVersion", 0));
    JS_SetPropertyStr(ctx, o, "version", JS_NewCFunction(ctx, js_version, "version", 0));
    JS_SetPropertyStr(ctx, o, "numFormat", JS_NewCFunction(ctx, js_num_format, "numFormat", 3));
    JS_SetPropertyStr(ctx, o, "numRange", JS_NewCFunction(ctx, js_num_range, "numRange", 4));
    JS_SetPropertyStr(ctx, o, "pluralSelect", JS_NewCFunction(ctx, js_plural_select, "pluralSelect", 4));
    JS_SetPropertyStr(ctx, o, "pluralCategories", JS_NewCFunction(ctx, js_plural_categories, "pluralCategories", 2));
    JS_SetPropertyStr(ctx, o, "dtPattern", JS_NewCFunction(ctx, js_dt_pattern, "dtPattern", 4));
    JS_SetPropertyStr(ctx, o, "dtHourCycle", JS_NewCFunction(ctx, js_dt_hour_cycle, "dtHourCycle", 1));
    JS_SetPropertyStr(ctx, o, "dtFormat", JS_NewCFunction(ctx, js_dt_format, "dtFormat", 4));
    JS_SetPropertyStr(ctx, o, "dtInterval", JS_NewCFunction(ctx, js_dt_interval, "dtInterval", 5));
    JS_SetPropertyStr(ctx, o, "locTag", JS_NewCFunction(ctx, js_loc_tag, "locTag", 2));
    JS_SetPropertyStr(ctx, o, "locInfo", JS_NewCFunction(ctx, js_loc_info, "locInfo", 2));
    JS_SetPropertyStr(ctx, o, "rtFormat", JS_NewCFunction(ctx, js_rt_format, "rtFormat", 5));
    JS_SetPropertyStr(ctx, o, "listFormat", JS_NewCFunction(ctx, js_list_format, "listFormat", 4));
    JS_SetPropertyStr(ctx, o, "collOpen", JS_NewCFunction(ctx, js_coll_open, "collOpen", 5));
    JS_SetPropertyStr(ctx, o, "coll", JS_NewCFunction(ctx, js_coll, "coll", 3));
    JS_SetPropertyStr(ctx, o, "lcNative", JS_NewCFunction(ctx, js_lc_native, "lcNative", 1));
    JS_SetPropertyStr(ctx, global, "__cyberICU", o);
}

/* (on a thread at a tab's start, while its first page is still on the way:
 * icu.dll loaded and the default locale's date data read in, which the first
 * Intl.DateTimeFormat paid on the main thread in the middle of a page's
 * scripts, ~30 ms on github.com.  Only ICU's own state: its data caches are
 * thread-safe, and this file's lookups stay the main thread's.) */
void icu_prewarm(void)
{
#ifdef _WIN32
    if (getenv("CYBER_NO_ICU") || getenv("CYBER_NO_ICU_PREWARM")) return;
    HMODULE m = LoadLibraryA("icu.dll");
    if (!m) return;
    typedef UDateTimePatternGenerator *(*PgOpen)(const char *, UErrorCode *);
    typedef void (*PgClose)(UDateTimePatternGenerator *);
    typedef int (*PgHour)(const UDateTimePatternGenerator *, UErrorCode *);
    typedef UCalendar *(*CalOpen)(const UChar *, int32_t, const char *, int, UErrorCode *);
    typedef void (*CalClose)(UCalendar *);
    PgOpen pg_open = (PgOpen)(void *)GetProcAddress(m, "udatpg_open");
    PgClose pg_close = (PgClose)(void *)GetProcAddress(m, "udatpg_close");
    PgHour pg_hour = (PgHour)(void *)GetProcAddress(m, "udatpg_getDefaultHourCycle");
    CalOpen cal_open = (CalOpen)(void *)GetProcAddress(m, "ucal_open");
    CalClose cal_close = (CalClose)(void *)GetProcAddress(m, "ucal_close");
    UErrorCode e = 0;
    if (pg_open && pg_close) {
        UDateTimePatternGenerator *g = pg_open("en-US", &e);
        if (g && !U_FAILURE(e) && pg_hour) { UErrorCode e2 = 0; (void)pg_hour(g, &e2); }
        if (g) pg_close(g);
    }
    e = 0;
    if (cal_open && cal_close) {
        UCalendar *c = cal_open(NULL, -1, "en-US", 0, &e);
        if (c) cal_close(c);
    }
#endif
}
