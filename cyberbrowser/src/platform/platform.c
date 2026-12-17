/*
 * Platform Abstraction Layer - Common Implementation
 */

#include "platform.h"
#include <stdlib.h>
#include <string.h>

/* Default log level - can be overridden via BROWSER_EMULATOR_LOG environment variable
 * Levels: 0=DEBUG, 1=INFO, 2=WARN, 3=ERROR
 * Default is WARN to suppress verbose output during normal operation
 */
static LogLevel g_log_level = LOG_LEVEL_WARN;
static int g_log_level_initialized = 0;

static void init_log_level(void) {
    if (g_log_level_initialized) return;
    
    const char *env = getenv("BROWSER_EMULATOR_LOG");
    if (env) {
        if (strcmp(env, "DEBUG") == 0 || strcmp(env, "0") == 0) {
            g_log_level = LOG_LEVEL_DEBUG;
        } else if (strcmp(env, "INFO") == 0 || strcmp(env, "1") == 0) {
            g_log_level = LOG_LEVEL_INFO;
        } else if (strcmp(env, "WARN") == 0 || strcmp(env, "2") == 0) {
            g_log_level = LOG_LEVEL_WARN;
        } else if (strcmp(env, "ERROR") == 0 || strcmp(env, "3") == 0) {
            g_log_level = LOG_LEVEL_ERROR;
        }
    }
    g_log_level_initialized = 1;
}

void platform_log_set_level(LogLevel level) {
    g_log_level = level;
    g_log_level_initialized = 1;
}

LogLevel platform_get_log_level(void) {
    if (!g_log_level_initialized) {
        init_log_level();
    }
    return g_log_level;
}

void* platform_malloc(size_t size) {
    return malloc(size);
}

void* platform_calloc(size_t nmemb, size_t size) {
    return calloc(nmemb, size);
}

void* platform_realloc(void *ptr, size_t size) {
    return realloc(ptr, size);
}

void platform_free(void *ptr) {
    free(ptr);
}

/* ============================================================================
 * User agent: the Chrome major by the date
 * ============================================================================
 * Chrome ships a stable major every two weeks (chromiumdash's schedule: 159 on 2026-12-08, then a holiday gap, 160 on
 * 2027-01-05, 161 on 01-19, 162 on 02-02 ... 165 on 03-16), skipping one release around each new year.  The claim
 * lags the schedule by one cadence (a release counts two weeks after its date) and drops one major per year for the
 * holiday skip, so a slipped release doesn't have it name a Chrome not out yet; sites don't mind one behind (Docs'
 * "no longer supported" came at ~2.5 years).  Built once, before main, so every thread reads finished strings. */
#include <time.h>
#define CYBER_UA_ANCHOR_MAJOR 160
#define CYBER_UA_ANCHOR_DAY   20823   /* 2027-01-05, 160's stable date, in days since 1970-01-01 (UTC) */
#define CYBER_UA_CADENCE_DAYS 14
#define CYBER_UA_LAG_DAYS     14

static char g_ua_major[16], g_ua[320], g_ua_hdr[340], g_ch_ua[200], g_ch_ua_hdr[220];

static void cyber_ua_build(void)
{
    if (g_ua[0]) return;
    int major = 0;
    const char *ov = getenv("CYBER_CHROME_MAJOR");
    if (ov && *ov) major = atoi(ov);
    if (major <= 0) {
        long long day = (long long)time(NULL) / 86400;
        long long since = day - CYBER_UA_ANCHOR_DAY - CYBER_UA_LAG_DAYS;
        if (since < 0) major = CYBER_UA_ANCHOR_MAJOR - 1;   /* (159, out since 2026-12-08; a clock set earlier too) */
        else major = CYBER_UA_ANCHOR_MAJOR + (int)(since / CYBER_UA_CADENCE_DAYS)
                     - (int)((day - CYBER_UA_ANCHOR_DAY) * 4 / 1461);   /* (one holiday skip per year) */
    }
    snprintf(g_ua_major, sizeof g_ua_major, "%d", major);
    snprintf(g_ua, sizeof g_ua, "Mozilla/5.0 (" CYBER_UA_OS ") AppleWebKit/537.36 (KHTML, like Gecko) Chrome/%d.0.0.0 "
             CYBER_UA_MOBILE "Safari/537.36 " CYBER_BROWSER_NAME "/" CYBER_BROWSER_VERSION, major);
    snprintf(g_ua_hdr, sizeof g_ua_hdr, "User-Agent: %s", g_ua);
    snprintf(g_ch_ua, sizeof g_ch_ua, "\"" CYBER_BROWSER_NAME "\";v=\"" CYBER_BROWSER_MAJOR "\", \"Chromium\";v=\"%d\", "
             "\"Not.A/Brand\";v=\"24\"", major);
    snprintf(g_ch_ua_hdr, sizeof g_ch_ua_hdr, "sec-ch-ua: %s", g_ch_ua);
}
#if defined(__GNUC__) || defined(__clang__)
__attribute__((constructor)) static void cyber_ua_ctor(void) { cyber_ua_build(); }
#endif
const char *cyber_chrome_major(void)       { cyber_ua_build(); return g_ua_major; }
const char *cyber_user_agent(void)         { cyber_ua_build(); return g_ua; }
const char *cyber_user_agent_header(void)  { cyber_ua_build(); return g_ua_hdr; }
const char *cyber_sec_ch_ua(void)          { cyber_ua_build(); return g_ch_ua; }
const char *cyber_sec_ch_ua_header(void)   { cyber_ua_build(); return g_ch_ua_hdr; }
