/* ASCII-only case-insensitive compares.  msvcrt's strcasecmp/strncasecmp
 * (_stricmp/_strnicmp) go through the C runtime's locale every call, which
 * showed up at several percent of a page load in style matching and
 * declaration applying (2026-12-02, github.com).  CSS keywords and property
 * names fold ASCII only, so these give the same answers.
 * Include after <string.h>/<strings.h>: the macros below take the names over
 * for the rest of the file. */
#ifndef CB_ASCII_CASE_H
#define CB_ASCII_CASE_H

#include <stddef.h>
#include <string.h>
#ifndef _MSC_VER
#include <strings.h>
#endif

static inline int cb_ascii_lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

static inline int cb_ascii_strcasecmp(const char *a, const char *b)
{
    for (;; a++, b++) {
        int x = cb_ascii_lower((unsigned char)*a), y = cb_ascii_lower((unsigned char)*b);
        if (x != y || !x) return x - y;
    }
}

static inline int cb_ascii_strncasecmp(const char *a, const char *b, size_t n)
{
    for (; n; n--, a++, b++) {
        int x = cb_ascii_lower((unsigned char)*a), y = cb_ascii_lower((unsigned char)*b);
        if (x != y || !x) return x - y;
    }
    return 0;
}

#undef strcasecmp
#undef strncasecmp
#define strcasecmp cb_ascii_strcasecmp
#define strncasecmp cb_ascii_strncasecmp

#endif
