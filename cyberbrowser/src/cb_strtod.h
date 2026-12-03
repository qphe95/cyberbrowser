/* cb_strtod: strtod without the C runtime's lock for the numbers CSS writes.
 *
 * MinGW's strtod (gdtoa) takes a process-wide lock for its bignum pool on
 * every call, so the style threads, which parse lengths and numbers from
 * declaration text for every element, queued on it: on github.com a
 * quarter of the parallel restyle's time was spent in strtod and its lock.
 *
 * The fast path is exact: a decimal with an integer mantissa below 2^53 and
 * a power of ten at most 1e22 is one correctly rounded multiply or divide
 * (Clinger), the same double strtod gives.  Anything else (more digits,
 * larger exponents, hex, inf, nan) goes to strtod.
 *
 * Include it after <stdlib.h>; with CB_STRTOD_MACRO defined first, it also
 * makes strtod in the including file mean cb_strtod. */
#ifndef CB_STRTOD_H
#define CB_STRTOD_H

#include <stdlib.h>
#include <stdint.h>

static inline double cb_strtod(const char *s, char **end)
{
    static const double p10[] = {
        1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11,
        1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
    };
    const char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\v' || *p == '\f' || *p == '\r') p++;
    int neg = 0;
    if (*p == '+' || *p == '-') { neg = *p == '-'; p++; }
    if (!((*p >= '0' && *p <= '9') || (*p == '.' && p[1] >= '0' && p[1] <= '9'))) return (strtod)(s, end);
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) return (strtod)(s, end);
    uint64_t m = 0;
    int nd = 0, e10 = 0;
    while (*p == '0') p++;
    for (; *p >= '0' && *p <= '9'; p++) {
        if (nd >= 18) return (strtod)(s, end);
        m = m * 10 + (uint64_t)(*p - '0');
        nd++;
    }
    if (*p == '.') {
        p++;
        if (!nd) for (; *p == '0'; p++) e10--;
        for (; *p >= '0' && *p <= '9'; p++) {
            if (nd >= 18) return (strtod)(s, end);
            m = m * 10 + (uint64_t)(*p - '0');
            nd++;
            e10--;
        }
    }
    if (*p == 'e' || *p == 'E') {
        const char *q = p + 1;
        int eneg = 0;
        if (*q == '+' || *q == '-') { eneg = *q == '-'; q++; }
        if (*q >= '0' && *q <= '9') {
            int ex = 0;
            for (; *q >= '0' && *q <= '9'; q++) {
                if (ex > 10000) return (strtod)(s, end);
                ex = ex * 10 + (*q - '0');
            }
            e10 += eneg ? -ex : ex;
            p = q;
        }
    }
    double v;
    if (m == 0) v = 0.0;
    else {
        if (m >= ((uint64_t)1 << 53) || e10 > 22 || e10 < -22) return (strtod)(s, end);
        v = (double)m;
        v = e10 >= 0 ? v * p10[e10] : v / p10[-e10];
    }
    if (end) *end = (char *)p;
    return neg ? -v : v;
}

#ifdef CB_STRTOD_MACRO
#define strtod cb_strtod
#endif

#endif /* CB_STRTOD_H */
