/* Same-origin <iframe> (HTML section 4.8.5 and 7.3, "nested browsing
 * contexts"): each frame's document lives in a realm of its own, a JS
 * context of the one runtime with the whole browser API installed, whose
 * global object is the frame's window.
 *
 * Setting an iframe's src queues a navigation; the event loop runs it
 * (frame_api_process, from timer_process_due): the page is fetched,
 * parsed into the frame's document with its scripts run in the frame's
 * realm (html_page_stream_begin_frame), DOMContentLoaded and load fire in
 * the frame, then load fires on the iframe element.  A frame whose iframe
 * leaves its document is discarded: its timers are cleared and its realm
 * unrooted.
 *
 * Frames of other origins load too, in the page's process
 * (SANDBOX_DESIGN.md section 9), behind the same-origin policy: across
 * origins a window is a stand-in made in the realm that looks
 * (cross_window), with postMessage, location (to navigate), parent, top,
 * frames, length and closed, and nothing else; contentDocument is null and
 * frameElement too.  Messages are queued and delivered by the event loop,
 * as a JSON clone, with the sender's origin and its stand-in as source.
 * Their requests say they are frame documents (HTTP_MODE_FRAME), and their
 * localStorage is their own origin's (storage_api.c), which the tab keeps
 * under the page's site.
 *
 * Nodes are wrapped in their document's realm (dom_wrap_set_realm_resolver),
 * so a parent reaching into a same-origin frame gets the frame's objects. */
#include <string.h>
#include <pthread.h>
#include "cyber_env.h"
#include <ctype.h>
#include <stdlib.h>
#include <stdio.h>
#include <quickjs.h>
#include <quickjs_gc_unified.h>
#include "browser_api_impl.h"
#include "browser_api_impl_internal.h"
#include "dom_js.h"
#include "dom_store.h"
#include "layout_api.h"
void timer_anim_wake(JSContextHandle ctx);
#include "dom_wrap.h"
#include "http_download.h"
#include "url_utils.h"
#include "html_media_extract.h"
#include "js_quickjs.h"
#include "platform.h"
#include "url_whatwg.h"

extern JSContextHandle g_js_context;
extern const char *g_cyber_start_url;
void timer_cancel_realm(JSContextHandle realm);
void timer_freeze_realm(JSContextHandle realm, bool frozen);
void timer_microtask_checkpoint(JSContextHandle ctx);

typedef enum { FRAME_EMPTY, FRAME_PENDING, FRAME_LOADED } FrameState;

/* One document of a frame's session history; a page in the back/forward
 * cache has its realm here (rooted) and its timers frozen. */
typedef struct FrameDoc {
    char url[8192];
    char key[48], id[48];       /* (its current entry's Navigation API key and id: dom_events.js __cyberFrameHistSet) */
    JSContextHandle ctx;
    NodeId doc;
} FrameDoc;
#define FRAME_HISTORY_MAX 32

typedef struct Frame {
    struct Frame *next;
    FrameDoc *hist;             /* its documents, oldest first */
    int hist_n, hist_i;         /* how many, and the current one */
    int traverse;               /* the navigation due goes this far through them */
    bool noopener;              /* a popup opened without an opener */
    uint32_t id;                /* its window's, for cross_window (the page's is 1) */
    GCValue factory;            /* its realm's cross_window maker (rooted when factory_made) */
    JSContextHandle alias_ctx;  /* a popup's first (about:blank) window, kept: what its opener's script holds stays its window */
    GCValue alias_win;          /* (rooted with alias_ctx; forwards to the window it has now, k_window_moved) */
    bool factory_made;
    NodeId iframe;              /* the <iframe> element, in the parent's document */
    JSContextHandle parent;     /* the parent's realm */
    JSContextHandle ctx;        /* the frame's realm (rooted), or null */
    NodeId doc;                 /* the frame's document */
    FrameState state;
    char url[8192];             /* the navigation's (or the loaded page's) URL */
    bool popup;                 /* window.open's: its element is in no document */
    bool unloaded;              /* its document unloaded as it went (frame_unload_tree) */
    bool hidden;                /* its element is not rendered, as of the parent's last layout here */
    double box_w, box_h;        /* its content box then */
    double zoom;                /* its zoom then */
    bool closing;               /* window.close(): gone at the next turn */
    bool view_transition;       /* the document it had opted into one to the next */
    char *vt_carry;             /* (its old state then, serialized, for the next document's transition) */
    char fallback_base[2048];   /* an about: frame: its base URL when it has no <base> */
    bool dead;                  /* its document is no longer fully active */
    char features[512];         /* window.open's features string, for its window's size, place and bars */
    char wname[256];            /* window.open's target name: its browsing context's name, until its realm is there */
    char domain[256];           /* document.domain as its document set it (domain_doc that document; 0 none set) */
    NodeId domain_doc;
    char coop[32];              /* its document's Cross-Origin-Opener-Policy value (normalized) */
    bool coop_severed;          /* a popup its COOP took from its opener: closed to it, no opener */
    bool coep;                  /* its document's Cross-Origin-Embedder-Policy is require-corp or credentialless */
    char referrer[8192];        /* the URL of the document that began the navigation due ("" none) */
    char initpol[40];           /* its referrer policy for this navigation (the iframe's referrerpolicy, else its document's; "" unknown) */
    /* (a navigation a service worker answers, sw.js: 1 waiting for it, 2 its response in sw_buf, 3 the network's, 4 a network error) */
    int sw_state;
    struct FrameFetch *nf;      /* (its document being fetched off the main thread: frame_fetch_start) */
    bool prefetched_nav;        /* (its document a speculation rule's prefetch: deliveryType navigational-prefetch) */
    uint8_t *post_body;         /* (a form's POST navigation of it: the body and its Content-Type, __cyberFramePost) */
    size_t post_len;
    char post_type[256];
    char init_origin[512];      /* (the origin of the document that began the navigation due: Sec-Fetch-Site's; "" the parent's) */
    char post_origin[512];      /* (the form's document's origin: the POST's Origin header) */
    char sw_url[2048];
    HttpBuffer sw_buf;
    char refpol[40];            /* its document's Referrer-Policy header's policy ("" none) */
    char csp[2][4096];          /* its document's Content-Security-Policy and -Report-Only headers (each joined with ", ") */
    char req_csp[1024];         /* its required CSP (CSP Embedded Enforcement): its element's csp attribute, else its parent's */
    char pp[2048];              /* its document's Permissions-Policy header */
    char re[2048];              /* its document's Reporting-Endpoints header */
    char st[2048];              /* its document's Server-Timing header */
    char ppro[2048];            /* its document's Permissions-Policy-Report-Only header */
    char cal[2048];             /* its document's Connection-Allowlist header */
} Frame;

static void frame_referrer_from(struct Frame *f, JSContextHandle initiator);
/* (Cross-Origin-Opener-Policy, HTML 7.1.3: a response's value, normalized; unsafe-none for what is not one) */
static void coop_of_headers(const char *h, size_t n, char *out, size_t cap) {
    snprintf(out, cap, "unsafe-none");
    for (size_t i = 0; h && i < n; ) {
        size_t e = i;
        while (e < n && h[e] != '\n') e++;
        const char *k = "cross-origin-opener-policy:";
        size_t kl = strlen(k);
        if (e - i > kl && !strncasecmp(h + i, k, kl)) {
            const char *v = h + i + kl, *ve = h + e;
            while (v < ve && (*v == ' ' || *v == '\t')) v++;
            const char *t = v;
            while (t < ve && *t != ';' && *t != ' ' && *t != '\t' && *t != '\r') t++;
            size_t tl = (size_t)(t - v);
            static const char *const ok[] = { "same-origin", "same-origin-allow-popups", "noopener-allow-popups", "unsafe-none" };
            for (int q = 0; q < 4; q++) if (tl == strlen(ok[q]) && !strncmp(v, ok[q], tl)) { snprintf(out, cap, "%s", ok[q]); return; }
            return;
        }
        i = e + 1;
    }
}
/* (a response's Cross-Origin-Embedder-Policy is require-corp or credentialless, HTML 7.1.4) */
static bool coep_of_headers(const char *h, size_t n) {
    const char *k = "cross-origin-embedder-policy:";
    size_t kl = strlen(k);
    for (size_t i = 0; h && i < n; ) {
        size_t e = i;
        while (e < n && h[e] != '\n') e++;
        if (e - i > kl && !strncasecmp(h + i, k, kl)) {
            const char *v = h + i + kl, *ve = h + e;
            while (v < ve && (*v == ' ' || *v == '\t')) v++;
            const char *t = v;
            while (t < ve && *t != ';' && *t != ' ' && *t != '\t' && *t != '\r') t++;
            size_t tl = (size_t)(t - v);
            return (tl == 12 && !strncmp(v, "require-corp", 12)) || (tl == 14 && !strncmp(v, "credentialless", 14));
        }
        i = e + 1;
    }
    return false;
}
/* (a response's Referrer-Policy: its last policy token that is one, "" none; Referrer Policy 4.1) */
static void refpol_of_headers(const char *h, size_t n, char *out, size_t cap) {
    static const char *const ok[] = { "no-referrer", "no-referrer-when-downgrade", "same-origin", "origin", "strict-origin",
                                      "origin-when-cross-origin", "strict-origin-when-cross-origin", "unsafe-url" };
    out[0] = 0;
    for (size_t i = 0; h && i < n; ) {
        size_t e = i;
        while (e < n && h[e] != '\n') e++;
        const char *k = "referrer-policy:";
        size_t kl = strlen(k);
        if (e - i > kl && !strncasecmp(h + i, k, kl)) {
            const char *v = h + i + kl, *ve = h + e;
            while (v < ve) {
                while (v < ve && (*v == ' ' || *v == '\t' || *v == ',')) v++;
                const char *t = v;
                while (t < ve && *t != ',' && *t != ' ' && *t != '\t' && *t != '\r') t++;
                size_t tl = (size_t)(t - v);
                for (int q = 0; q < 8; q++)
                    if (tl == strlen(ok[q]) && !strncasecmp(v, ok[q], tl)) snprintf(out, cap, "%s", ok[q]);
                v = t;
                while (v < ve && *v != ',') v++;
            }
        }
        i = e + 1;
    }
}
/* (worker_api.c: a worker's script response's Referrer-Policy, the worker's policy) */
void frame_refpol_of_headers(const char *h, size_t n, char *out, size_t cap) { refpol_of_headers(h, n, out, cap); }
/* (a response's Content-Security-Policy (ro: -Report-Only) header lines' values, joined with ", "; CSP 4.1) */
void csp_of_headers(const char *h, size_t n, bool ro, char *out, size_t cap) {
    out[0] = 0;
    const char *k = ro ? "content-security-policy-report-only:" : "content-security-policy:";
    size_t kl = strlen(k), o = 0;
    for (size_t i = 0; h && i < n; ) {
        size_t e = i;
        while (e < n && h[e] != '\n') e++;
        if (e - i > kl && !strncasecmp(h + i, k, kl)) {
            const char *v = h + i + kl, *ve = h + e;
            while (v < ve && (*v == ' ' || *v == '\t')) v++;
            while (ve > v && (ve[-1] == '\r' || ve[-1] == ' ' || ve[-1] == '\t')) ve--;
            size_t vl = (size_t)(ve - v);
            if (o + vl + 3 < cap) {
                if (o) { out[o++] = ','; out[o++] = ' '; }
                memcpy(out + o, v, vl);
                o += vl;
                out[o] = 0;
            }
        }
        i = e + 1;
    }
}
/* X-Frame-Options (HTML 7.4.6.2 "check a navigation response's adherence to X-Frame-Options"): whether the
 * response may be framed by its ancestors; a frame-ancestors directive in its enforced CSP wins over it */
static bool same_origin(const char *a, const char *b);
static Frame *frame_of_realm(JSContextHandle ctx);
static char *realm_origin(JSContextHandle ctx);
/* ---- CSP Embedded Enforcement: a frame's required CSP, and whether a response may be framed with it ---- */
static bool cspee_valid(const char *v) {
    if (!v || !v[0] || strlen(v) >= 4096) return false;
    for (const unsigned char *p = (const unsigned char *)v; *p; p++) if (*p < 0x20 || *p > 0x7e || *p == ',') return false;
    /* (each directive's name ALPHA / DIGIT / "-"; no reporting directives) */
    for (const char *p = v; *p; ) {
        while (*p == ' ' || *p == '\t' || *p == ';') p++;
        if (!*p) break;
        const char *ne = p;
        while (*ne && *ne != ' ' && *ne != '\t' && *ne != ';') ne++;
        for (const char *q = p; q < ne; q++) if (!isalnum((unsigned char)*q) && *q != '-') return false;
        if ((ne - p == 10 && !strncasecmp(p, "report-uri", 10)) || (ne - p == 9 && !strncasecmp(p, "report-to", 9))) return false;
        while (*ne && *ne != ';') ne++;
        p = ne;
    }
    return true;
}
/* (a header's value, the occurrences joined with ", ") */
static void cspee_header(const char *h, size_t n, const char *name, char *out, size_t cap) {
    out[0] = 0;
    size_t nl = strlen(name), o = 0;
    for (size_t i = 0; h && i < n; ) {
        size_t e = i;
        while (e < n && h[e] != '\n') e++;
        if (e - i > nl && !strncasecmp(h + i, name, nl) && h[i + nl] == ':') {
            const char *v = h + i + nl + 1, *ve = h + e;
            while (v < ve && (*v == ' ' || *v == '\t')) v++;
            while (ve > v && (ve[-1] == '\r' || ve[-1] == ' ')) ve--;
            int w = snprintf(out + o, cap - o, "%s%.*s", o ? ", " : "", (int)(ve - v), v);
            if (w > 0 && (size_t)w < cap - o) o += (size_t)w;
        }
        i = e + 1;
    }
}
/* (a policy's directive's source list, lowercased tokens separated by one space; false if it has none) */
static bool cspee_directive(const char *pol, const char *name, char *out, size_t cap) {
    size_t nl = strlen(name);
    for (const char *p = pol; p && *p; ) {
        while (*p == ' ' || *p == ';') p++;
        const char *e = p;
        while (*e && *e != ';') e++;
        const char *ne = p;
        while (ne < e && *ne != ' ') ne++;
        if ((size_t)(ne - p) == nl && !strncasecmp(p, name, nl)) {
            size_t o = 0;
            for (const char *t = ne; t < e && o + 2 < cap; t++) {
                char c = *t;
                if (c == ' ' || c == '\t') { if (o && out[o - 1] != ' ') out[o++] = ' '; continue; }
                out[o++] = (char)tolower((unsigned char)c);
            }
            while (o && out[o - 1] == ' ') o--;
            out[o] = 0;
            return true;
        }
        p = e;
    }
    return false;
}
static bool cspee_has(const char *list, const char *tok) {
    size_t tl = strlen(tok);
    for (const char *p = list; *p; ) {
        while (*p == ' ') p++;
        const char *e = p;
        while (*e && *e != ' ') e++;
        if ((size_t)(e - p) == tl && !strncmp(p, tok, tl)) return true;
        p = e;
    }
    return false;
}
/* (a source expression's parts: scheme ("" none), host ("" a scheme-source), port ("" default, "*"), path) */
typedef struct { char scheme[32], host[256], port[16], path[512]; bool kw; } CspSrc;
static void cspee_parse_src(const char *t, CspSrc *o) {
    memset(o, 0, sizeof *o);
    if (t[0] == '\'') { o->kw = true; snprintf(o->host, sizeof o->host, "%s", t); return; }
    const char *p = t, *ss = strstr(t, "://");
    size_t tl = strlen(t);
    if (!ss && tl > 1 && t[tl - 1] == ':' && !strchr(t, '/')) { snprintf(o->scheme, sizeof o->scheme, "%.*s", (int)(tl - 1), t); return; }
    if (ss) { snprintf(o->scheme, sizeof o->scheme, "%.*s", (int)(ss - t), t); p = ss + 3; }
    const char *he = p;
    while (*he && *he != ':' && *he != '/') he++;
    snprintf(o->host, sizeof o->host, "%.*s", (int)(he - p), p);
    if (*he == ':') { const char *pe = he + 1; while (*pe && *pe != '/') pe++; snprintf(o->port, sizeof o->port, "%.*s", (int)(pe - he - 1), he + 1); he = pe; }
    snprintf(o->path, sizeof o->path, "%s", he);
}
static const char *cspee_default_port(const char *scheme) {
    return !strcmp(scheme, "https") || !strcmp(scheme, "wss") ? "443" : !strcmp(scheme, "http") || !strcmp(scheme, "ws") || !scheme[0] ? "80" : "";
}
/* (does required source rq allow everything response source rs allows?) */
static bool cspee_covers(const char *rq, const char *rs) {
    if (!strcmp(rq, rs)) return true;
    CspSrc a, b;
    cspee_parse_src(rq, &a);
    cspee_parse_src(rs, &b);
    if (a.kw || b.kw) return false;
    bool net_b = !b.scheme[0] || !strcmp(b.scheme, "http") || !strcmp(b.scheme, "https") || !strcmp(b.scheme, "ws") || !strcmp(b.scheme, "wss");
    if (!strcmp(rq, "*")) return net_b && strcmp(rs, "*") != 0 ? true : !strcmp(rs, "*");
    /* (a scheme-source: the scheme, or its secure upgrade) */
    if (!a.host[0]) {
        if (!b.scheme[0]) return false;
        return !strcmp(a.scheme, b.scheme) || (!strcmp(a.scheme, "http") && !strcmp(b.scheme, "https")) || (!strcmp(a.scheme, "ws") && !strcmp(b.scheme, "wss"));
    }
    if (!b.host[0]) return false;
    if (a.scheme[0]) {
        if (!b.scheme[0]) return !strcmp(a.scheme, "http") || !strcmp(a.scheme, "https");
        if (strcmp(a.scheme, b.scheme) && !(!strcmp(a.scheme, "http") && !strcmp(b.scheme, "https"))) return false;
    } else if (b.scheme[0] && strcmp(b.scheme, "http") && strcmp(b.scheme, "https")) return false;
    /* (hosts: a *. wildcard covers its subdomains and the same wildcard) */
    if (a.host[0] == '*' && a.host[1] == '.') {
        const char *suf = a.host + 1;
        size_t sl = strlen(suf), bl = strlen(b.host);
        if (!(bl > sl && !strcasecmp(b.host + bl - sl, suf))) return false;
    } else if (!strcmp(a.host, "*")) {
    } else if (strcasecmp(a.host, b.host)) return false;
    /* (ports) */
    if (strcmp(a.port, "*")) {
        if (!strcmp(b.port, "*")) return false;
        const char *ap = a.port[0] ? a.port : cspee_default_port(a.scheme), *bp = b.port[0] ? b.port : cspee_default_port(b.scheme[0] ? b.scheme : a.scheme);
        if (strcmp(ap, bp) && !(!a.port[0] && !strcmp(a.scheme, "http") && !strcmp(bp, "443"))) return false;
    }
    /* (paths: a directory covers what is under it) */
    if (a.path[0] && strcmp(a.path, "/")) {
        size_t al = strlen(a.path);
        if (a.path[al - 1] == '/') { if (strncmp(b.path, a.path, al)) return false; }
        else if (strcmp(a.path, b.path)) return false;
    }
    return true;
}
static bool cspee_list_covers(const char *list, const char *tok) {
    for (const char *p = list; *p; ) {
        while (*p == ' ') p++;
        const char *e = p;
        while (*e && *e != ' ') e++;
        char t[512];
        size_t tl = (size_t)(e - p) < sizeof t - 1 ? (size_t)(e - p) : sizeof t - 1;
        memcpy(t, p, tl);
        t[tl] = 0;
        p = e;
        if (tl && cspee_covers(t, tok)) return true;
    }
    return false;
}
/* (does response policy rp restrict directive name at least as much as source list rl? every source it allows the
 * required list allows too; 'none' allows nothing) */
static bool cspee_dir_subsumed(const char *rp, const char *name, const char *rl) {
    char got[1024];
    static const char *const fetchd[] = { "script-src", "style-src", "img-src", "font-src", "connect-src", "media-src", "object-src",
                                          "frame-src", "child-src", "worker-src", "manifest-src", NULL };
    bool have = cspee_directive(rp, name, got, sizeof got);
    if (!have) {
        bool fd = false;
        for (int k = 0; fetchd[k]; k++) if (!strcmp(fetchd[k], name)) fd = true;
        if (fd) have = cspee_directive(rp, "default-src", got, sizeof got);
    }
    if (!have) return false;
    if (!got[0] || !strcmp(got, "'none'")) return true;
    for (const char *p = got; *p; ) {
        while (*p == ' ') p++;
        const char *e = p;
        while (*e && *e != ' ') e++;
        char tok[512];
        size_t tl = (size_t)(e - p) < sizeof tok - 1 ? (size_t)(e - p) : sizeof tok - 1;
        memcpy(tok, p, tl);
        tok[tl] = 0;
        p = e;
        if (!tl || !strcmp(tok, "'report-sample'")) continue;
        if (!cspee_list_covers(rl, tok)) return false;
    }
    return true;
}
/* (do the response's policies subsume the required one: each of its directives restricted by one of them) */
static bool cspee_subsumes(const char *resp, const char *req) {
    if (!resp || !resp[0]) return false;
    for (const char *p = req; *p; ) {
        while (*p == ' ' || *p == ';') p++;
        if (!*p) break;
        const char *e = p;
        while (*e && *e != ';') e++;
        char name[64];
        size_t nl = 0;
        for (const char *q = p; q < e && *q != ' ' && nl + 1 < sizeof name; q++) name[nl++] = (char)tolower((unsigned char)*q);
        name[nl] = 0;
        char rl[1024];
        cspee_directive(req, name, rl, sizeof rl);
        bool ok = false;
        /* (the response's policies, separated by commas) */
        for (const char *r = resp; *r && !ok; ) {
            const char *re = strchr(r, ',');
            size_t L = re ? (size_t)(re - r) : strlen(r);
            char pol[4096];
            if (L >= sizeof pol) L = sizeof pol - 1;
            memcpy(pol, r, L);
            pol[L] = 0;
            if (cspee_dir_subsumed(pol, name, rl)) ok = true;
            r = re ? re + 1 : r + strlen(r);
        }
        if (!ok) return false;
        p = e;
    }
    return true;
}
/* (may this response be framed under required CSP req? Allow-CSP-From: * or the parent's origin (then *adopt the policy);
 * else its own policies subsuming it) */
static bool cspee_allows(const char *h, size_t n, const char *req, const char *parent_origin, bool *adopt) {
    char acf[512], csp[4096];
    *adopt = false;
    cspee_header(h, n, "allow-csp-from", acf, sizeof acf);
    if (acf[0] && (!strcmp(acf, "*") || (parent_origin && !strcasecmp(acf, parent_origin)))) { *adopt = true; return true; }
    cspee_header(h, n, "content-security-policy", csp, sizeof csp);
    return cspee_subsumes(csp, req);
}

static bool xfo_allows(const char *h, size_t n, const char *csp, const char *dest, JSContextHandle parent)
{
    for (const char *q = csp; q && *q; q++) if (!strncasecmp(q, "frame-ancestors", 15)) return true;
    static const char k[] = "x-frame-options:";
    const size_t kl = sizeof k - 1;
    char vals[8][32];
    int nv = 0;
    bool invalid = false;
    for (size_t i = 0; h && i < n; ) {
        size_t e = i;
        while (e < n && h[e] != '\n') e++;
        if (e - i >= kl && !strncasecmp(h + i, k, kl)) {
            const char *v = h + i + kl, *ve = h + e;
            /* (split at commas, each trimmed and lowercased) */
            while (v <= ve) {
                const char *c = v;
                while (c < ve && *c != ',') c++;
                const char *a = v, *b = c;
                while (a < b && (*a == ' ' || *a == '\t')) a++;
                while (b > a && (b[-1] == '\r' || b[-1] == ' ' || b[-1] == '\t')) b--;
                char one[32];
                size_t l = (size_t)(b - a);
                if (l >= sizeof one) { invalid = true; l = 0; }
                for (size_t q = 0; q < l; q++) one[q] = (char)tolower((unsigned char)a[q]);
                one[l] = 0;
                bool dup = false;
                for (int q = 0; q < nv; q++) if (!strcmp(vals[q], one)) dup = true;
                if (!dup && nv < 8) snprintf(vals[nv++], sizeof vals[0], "%s", one);
                v = c + 1;
            }
        }
        i = e + 1;
    }
    (void)invalid;
    if (!nv) return true;
    if (nv > 1) {
        for (int q = 0; q < nv; q++) if (!strcmp(vals[q], "deny") || !strcmp(vals[q], "allowall") || !strcmp(vals[q], "sameorigin")) return false;
        return true;
    }
    if (!strcmp(vals[0], "deny")) return false;
    if (!strcmp(vals[0], "sameorigin")) {
        struct Frame *pf;
        for (JSContextHandle c = parent; SAFE_VALID(c); c = pf ? pf->parent : NULL) {
            char *o = realm_origin(c);
            bool same = o && same_origin(o, dest);
            free(o);
            if (!same) return false;
            pf = frame_of_realm(c);
        }
    }
    return true;
}
static char g_page_csp[2][4096];
static char g_page_pp[2048];
static char g_page_re[2048];
static char g_page_st[2048];
static char g_page_ppro[2048];
static char g_page_cal[2048];
/* (a header's values, joined with ", ") */
static void header_join(const char *h, size_t n, const char *name, char *out, size_t cap) {
    out[0] = 0;
    size_t kl = strlen(name), o = 0;
    for (size_t i = 0; h && i < n; ) {
        size_t e = i;
        while (e < n && h[e] != '\n') e++;
        if (e - i > kl && !strncasecmp(h + i, name, kl) && h[i + kl] == ':') {
            const char *v = h + i + kl + 1, *ve = h + e;
            while (v < ve && (*v == ' ' || *v == '\t')) v++;
            while (ve > v && (ve[-1] == '\r' || ve[-1] == ' ' || ve[-1] == '\t')) ve--;
            size_t vl = (size_t)(ve - v);
            if (o + vl + 3 < cap) { if (o) { out[o++] = ','; out[o++] = ' '; } memcpy(out + o, v, vl); o += vl; out[o] = 0; }
        }
        i = e + 1;
    }
}
/* A document's Link header's preloads (HTML "process a link header"): each rel=preload (and modulepreload, prefetch)
 * fetched for the document to take later, its destination, mode and referrer policy the link's
 * (base: the document's URL; refpol: its policy, "" the default) */
static void link_preloads(const char *h, size_t n, const char *base, const char *refpol, bool sub);
void frame_link_header_preloads(const char *h, size_t n, const char *base, const char *refpol) { link_preloads(h, n, base, refpol, false); }
/* (a subresource's response's Link header: its preloads, with no referrer whatever it says: it must not leak the page's
 * URL across origins) */
void frame_subresource_link_preloads(const char *h, size_t n, const char *base) { link_preloads(h, n, base, "no-referrer", true); }
static void link_preloads(const char *h, size_t n, const char *base, const char *refpol, bool sub) {
    char all[8192];
    header_join(h, n, "link", all, sizeof all);
    if (!all[0] || !base || !base[0]) return;
    for (const char *p = all; *p; ) {
        while (*p == ' ' || *p == ',' || *p == '\t') p++;
        if (*p != '<') { while (*p && *p != ',') p++; continue; }
        const char *ue = strchr(p + 1, '>');
        if (!ue) break;
        char href[2048];
        size_t ul = (size_t)(ue - p - 1);
        if (ul >= sizeof href) ul = sizeof href - 1;
        memcpy(href, p + 1, ul);
        href[ul] = 0;
        p = ue + 1;
        char rel[128] = "", as[32] = "", pol[40] = "";
        bool cors = false;
        /* (its parameters: ; name[=value], a value quoted or not; up to the next comma outside quotes) */
        while (*p && *p != ',') {
            while (*p == ' ' || *p == '\t' || *p == ';') p++;
            if (!*p || *p == ',') break;
            char nm[32];
            size_t k = 0;
            while (*p && *p != '=' && *p != ';' && *p != ',' && *p != ' ') { if (k + 1 < sizeof nm) nm[k++] = (char)tolower((unsigned char)*p); p++; }
            nm[k] = 0;
            while (*p == ' ') p++;
            char val[256] = "";
            if (*p == '=') {
                p++;
                while (*p == ' ') p++;
                k = 0;
                if (*p == '"') { p++; while (*p && *p != '"') { if (k + 1 < sizeof val) val[k++] = *p; p++; } if (*p == '"') p++; }
                else while (*p && *p != ';' && *p != ',') { if (k + 1 < sizeof val) val[k++] = *p; p++; }
                while (k && (val[k - 1] == ' ' || val[k - 1] == '\t')) k--;
                val[k] = 0;
            }
            if (!strcmp(nm, "rel") && !rel[0]) snprintf(rel, sizeof rel, "%s", val);
            else if (!strcmp(nm, "as") && !as[0]) snprintf(as, sizeof as, "%s", val);
            else if (!strcmp(nm, "referrerpolicy") && !pol[0]) snprintf(pol, sizeof pol, "%s", val);
            else if (!strcmp(nm, "crossorigin")) cors = true;
        }
        bool preload = false, modpre = false, icon = false, sheet = false;
        for (const char *r = rel; *r; ) {
            while (*r == ' ') r++;
            const char *e = r;
            while (*e && *e != ' ') e++;
            if (e - r == 7 && !strncasecmp(r, "preload", 7)) preload = true;
            if (e - r == 13 && !strncasecmp(r, "modulepreload", 13)) modpre = true;
            if (e - r == 4 && !strncasecmp(r, "icon", 4)) icon = true;
            if (e - r == 10 && !strncasecmp(r, "stylesheet", 10)) sheet = true;
            r = e;
        }
        if (!preload && !modpre && !icon && !sheet) continue;
        static const char *const dests[][2] = { { "fetch", "empty" }, { "font", "font" }, { "image", "image" }, { "script", "script" },
            { "style", "style" }, { "track", "track" } };   /* (audio, video and json: not preloaded, as browsers do) */
        const char *dest = NULL;
        size_t q = 0;
        if (modpre) { dest = "script"; cors = true; }
        else if (!preload && icon) dest = "empty";
        else if (!preload && sheet) dest = "style";
        else for (; q < sizeof dests / sizeof dests[0]; q++) if (!strcasecmp(as, dests[q][0])) { dest = dests[q][1]; if (q < 2) cors = true; break; }
        if (!dest) continue;
        char *abs = wurl_resolve(base, href);
        if (!abs || (strncasecmp(abs, "http://", 7) && strncasecmp(abs, "https://", 8))) { free(abs); continue; }
        static const char *const pols[] = { "no-referrer", "no-referrer-when-downgrade", "same-origin", "origin", "strict-origin",
            "origin-when-cross-origin", "strict-origin-when-cross-origin", "unsafe-url" };
        bool known = false;
        for (size_t i = 0; i < 8 && !known; i++) known = !strcasecmp(pol, pols[i]);
        if (!known || sub) snprintf(pol, sizeof pol, "%s", refpol && refpol[0] ? refpol : "strict-origin-when-cross-origin");
        for (char *c = pol; *c; c++) *c = (char)tolower((unsigned char)*c);
        char note[2400], ref[2100];
        snprintf(ref, sizeof ref, "%s", base);
        char *hash = strchr(ref, '#');
        if (hash) *hash = 0;
        snprintf(note, sizeof note, "%s%s|%s|%s", dest, cors ? ":cors" : "", pol, ref);
        http_note_url_destination(abs, note);
        http_mark_preload(abs);
        { extern void dom_fetch_prefetch_first(const char *url); dom_fetch_prefetch_first(abs); }
        free(abs);
    }
}
bool g_page_has_csp;            /* (html_media_extract.c: no preload scan's fetches before the policy is known) */
static char g_page_coop[32] = "unsafe-none";
static bool g_page_coep;
static char g_page_refpol[40] = "";
void frame_api_set_page_coop(const char *headers, size_t n) {
    /* (the page's Resource Timing entries: from its response on, layout_api.c; the same response told again: as it was) */
    {
        extern long g_rt_page_start;
        static unsigned long long rt_hash;
        unsigned long long hv = 1469598103934665603ULL;
        for (size_t i = 0; headers && i < n; i++) hv = (hv ^ (unsigned char)headers[i]) * 1099511628211ULL;
        if (hv != rt_hash || g_rt_page_start < 0) { rt_hash = hv; g_rt_page_start = (long)http_resource_log_count(); }
    }
    coop_of_headers(headers, n, g_page_coop, sizeof g_page_coop);
    g_page_coep = coep_of_headers(headers, n);
    refpol_of_headers(headers, n, g_page_refpol, sizeof g_page_refpol);
    { extern void http_set_page_referrer_policy(const char *p); http_set_page_referrer_policy(g_page_refpol); }
    csp_of_headers(headers, n, false, g_page_csp[0], sizeof g_page_csp[0]);
    header_join(headers, n, "permissions-policy", g_page_pp, sizeof g_page_pp);
    header_join(headers, n, "reporting-endpoints", g_page_re, sizeof g_page_re);
    header_join(headers, n, "server-timing", g_page_st, sizeof g_page_st);
    header_join(headers, n, "permissions-policy-report-only", g_page_ppro, sizeof g_page_ppro);
    header_join(headers, n, "connection-allowlist", g_page_cal, sizeof g_page_cal);
    /* (upgrade-insecure-requests in the page's header policy: its requests upgraded from the first, before any script) */
    for (const char *q = g_page_csp[0]; *q; q++) if (!strncasecmp(q, "upgrade-insecure-requests", 25)) { http_note_uir_page(); break; }
    csp_of_headers(headers, n, true, g_page_csp[1], sizeof g_page_csp[1]);
    g_page_has_csp = g_page_csp[0][0] || g_page_csp[1][0];
    /* (its Link header's preloads, once a response's) */
    {
        static unsigned long long last_hash;
        unsigned long long hv = 1469598103934665603ULL;
        for (size_t i = 0; headers && i < n; i++) hv = (hv ^ (unsigned char)headers[i]) * 1099511628211ULL;
        if (headers && n && hv != last_hash) {
            last_hash = hv;
            frame_link_header_preloads(headers, n, http_last_url(), g_page_refpol);
        }
    }
}

static Frame *g_frames;
static uint32_t g_next_id = 2;
static GCValue g_main_factory;      /* the page realm's cross_window maker */
static bool g_main_factory_made;
static bool g_processing;
static NodeId g_main_doc;       /* the page's document (g_dom_document changes while a frame's realm is made) */

static Frame *frame_of_iframe(NodeId iframe) {
    for (Frame *f = g_frames; f; f = f->next) if (f->iframe == iframe) return f;
    return NULL;
}

/* The window of a frame of realm ctx's document whose iframe's name is
 * name (WindowProperties' first case: a child navigable's target name); 0
 * for none. */
uint32_t frame_named_child(JSContextHandle ctx, const char *name, size_t len) {
    for (Frame *f = g_frames; f; f = f->next) {
        if (f->parent != ctx || !SAFE_VALID(f->ctx) || !dom_valid(f->iframe) || !dom_is_connected(f->iframe)) continue;
        const char *n = dom_get_attr_str(f->iframe, "name");
        if (n && strlen(n) == len && !memcmp(n, name, len)) return f->id;
    }
    return 0;
}


/* The <iframe> or <frame> element whose document doc is; 0 for none. */
/* The document of iframe or frame element el's browsing context; 0 for none. */
NodeId frame_content_document_of(NodeId el) {
    Frame *f = frame_of_iframe(el);
    return f && dom_valid(f->doc) ? f->doc : 0;
}

NodeId frame_container_of_document(NodeId doc) {
    for (Frame *f = g_frames; f; f = f->next) if (f->doc == doc && !f->popup && dom_valid(f->iframe)) return f->iframe;
    return 0;
}

static JSContextHandle realm_of_document(NodeId doc) {
    for (Frame *f = g_frames; f; f = f->next) if (f->doc == doc && SAFE_VALID(f->ctx)) return f->ctx;
    if (doc == g_main_doc) return g_js_context;
    return GC_HANDLE_NULL;
}

/* Another realm than ctx whose document doc is (a frame's): true with it in *out. */
bool frame_other_realm_of_document(JSContextHandle ctx, NodeId doc, JSContextHandle *out) {
    for (Frame *f = g_frames; f; f = f->next)
        if (f->doc == doc && SAFE_VALID(f->ctx)) { if (f->ctx == ctx) return false; *out = f->ctx; return true; }
    return false;
}

/* The URL a realm's document has (its location), for resolving. */
static char *realm_url(JSContextHandle ctx) {
    GCValue loc = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "location");
    GCValue href = JS_IsObject(loc) ? JS_GetPropertyStr(ctx, loc, "href") : JS_UNDEFINED;
    const char *s = JS_IsString(href) ? JS_ToCString(ctx, href) : NULL;
    char *out = strdup(s && s[0] ? s : (g_cyber_start_url ? g_cyber_start_url : "about:blank"));
    return out;
}

static bool same_origin(const char *a, const char *b) {
    WUrl ua, ub;
    if (wurl_parse(a, strlen(a), NULL, &ua) != 0) return false;
    if (wurl_parse(b, strlen(b), NULL, &ub) != 0) { wurl_free(&ua); return false; }
    char *oa = wurl_origin(&ua), *ob = wurl_origin(&ub);
    bool same = oa && ob && strcmp(oa, ob) == 0 && strcmp(oa, "null") != 0;
    free(oa); free(ob);
    wurl_free(&ua); wurl_free(&ub);
    return same;
}

static void root_value(GCValue v, bool add) {
    if (!GC_IS_REFERENCE(v)) return;
    GCHandle h = GC_VALUE_GET_HANDLE(v);
    if (h == GC_HANDLE_NULL) return;
    if (add) gc_add_root(h); else gc_remove_root(h);
}

/* ---- not fully active: the documents and globals of frames gone ---- */

static struct { NodeId *id; uint32_t n, cap; } g_dead_docs;
static uint32_t g_dead_any;

/* (kept, as event_path.c's: a symbol's atom is the runtime's; made anew for
 * another runtime, a document loaded in this process anew) */
static JSAtom inactive_atom(JSContextHandle ctx) {
    static JSAtom atom;
    static uint32_t serial;
    if (!atom || serial != JS_GetContextSerial(ctx)) {
        GCValue sym = JS_Eval(ctx, "Symbol.for('cyber.inactive')", 28, "<frame>", JS_EVAL_TYPE_GLOBAL);
        atom = JS_ValueToAtom(ctx, sym);
        serial = JS_GetContextSerial(ctx);
    }
    return atom;
}

static void dead_doc_add(NodeId doc) {
    if (!doc) return;
    uint32_t k = 0;
    for (uint32_t i = 0; i < g_dead_docs.n; i++)
        if (dom_valid(g_dead_docs.id[i])) g_dead_docs.id[k++] = g_dead_docs.id[i];
    g_dead_docs.n = k;
    if (k == g_dead_docs.cap) {
        g_dead_docs.cap = k ? k * 2 : 8;
        g_dead_docs.id = realloc(g_dead_docs.id, g_dead_docs.cap * sizeof(NodeId));
    }
    g_dead_docs.id[g_dead_docs.n++] = doc;
}

/* Whether doc is a document whose browsing context is gone: a frame's that was removed or closed (no live frame has it,
 * and it is not the page's); false for the page's and a live frame's. */
bool frame_document_discarded(NodeId doc) {
    if (!doc || doc == g_main_doc) return false;
    for (uint32_t i = 0; i < g_dead_docs.n; i++) if (g_dead_docs.id[i] == doc) return true;
    for (Frame *f = g_frames; f; f = f->next)
        if (f->doc == doc) return f->dead || f->closing || (!f->popup && (!dom_valid(f->iframe) || !dom_is_connected(f->iframe)));
    return false;
}

/* __cyberInactive(item, global): is item's document, or (not a node) its
 * realm's global, or the listener's global, not fully active? */
static GCValue js_inactive(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (!g_dead_any || argc < 2) return JS_FALSE;
    JSAtom a = inactive_atom(ctx);
    bool off = JS_IsObject(argv[1]) && JS_ToBool(ctx, JS_GetProperty(ctx, argv[1], a)) > 0;
    NodeId n = off || !JS_IsObject(argv[0]) ? DOM_NULL : dom_node_of(argv[0]);
    if (n) {
        NodeId d = dom_kind(n) == DOM_K_DOCUMENT ? n : dom_owner(n);
        for (uint32_t i = 0; i < g_dead_docs.n && !off; i++) off = g_dead_docs.id[i] == d;
    } else if (!off && JS_IsObject(argv[0])) {
        off = JS_ToBool(ctx, JS_GetProperty(ctx, argv[0], a)) > 0;
        GCValue fn = off ? JS_UNDEFINED : JS_GetPropertyStr(ctx, argv[0], "dispatchEvent");
        JSContextHandle realm = JS_IsFunction(ctx, fn) ? JS_GetFunctionRealmOf(ctx, fn) : NULL;
        if (realm) off = JS_ToBool(ctx, JS_GetProperty(ctx, JS_GetGlobalObject(realm), a)) > 0;
    }
    return JS_NewBool(ctx, off);
}

static void frame_index_define(JSContextHandle ctx);

/* (its frames with it) */
static void frame_mark_dead(Frame *f) {
    if (f->dead || !SAFE_VALID(f->ctx)) return;
    f->dead = true;
    g_dead_any++;
    dead_doc_add(f->doc);
    JSAtom a = inactive_atom(f->ctx);
    JS_SetProperty(f->ctx, JS_GetGlobalObject(f->ctx), a, JS_TRUE);
    /* (its window is closed now: its browsing context is gone) */
    JS_DefinePropertyValueStr(f->ctx, JS_GetGlobalObject(f->ctx), "closed", JS_TRUE, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    for (Frame *c = g_frames; c; c = c->next)
        if (c != f && c->parent == f->ctx) frame_mark_dead(c);
}

/* A node left its tree: the frames of the iframes that went with it aren't
 * fully active now (their realms go at the next turn, frame_api_process: a
 * script of theirs may be what's running). */
static void frame_unload_tree(Frame *f);
void frame_api_on_disconnect(void) {
    for (Frame *f = g_frames; f; f = f->next)
        if (!f->dead && !f->popup && SAFE_VALID(f->ctx) && !dom_is_connected(f->iframe)) {
            /* (its document unloaded first: pagehide and unload while it is still its window's) */
            if (f->state == FRAME_LOADED) frame_unload_tree(f);
            if (f->dead || !SAFE_VALID(f->ctx)) continue;
            frame_mark_dead(f);
            /* (window[i] has one less) */
            frame_index_define(f->parent);
        }
}

/* A cached page goes for good. */
static void frame_doc_drop(FrameDoc *d) {
    if (!SAFE_VALID(d->ctx)) { d->ctx = GC_HANDLE_NULL; return; }
    timer_freeze_realm(d->ctx, false);
    timer_cancel_realm(d->ctx);
    dom_realm_drop(d->ctx);
    gc_remove_root((GCHandle)d->ctx);
    d->ctx = GC_HANDLE_NULL;
}

static void frame_history_free(Frame *f) {
    for (int i = 0; i < f->hist_n; i++) frame_doc_drop(&f->hist[i]);
    free(f->hist);
    f->hist = NULL;
    f->hist_n = f->hist_i = 0;
}

/* The document just loaded takes its place: replacing the current one, or
 * after it, in place of what came after. */
static void frame_history_commit(Frame *f, const char *url, bool replace) {
    if (!f->hist) f->hist = (FrameDoc *)calloc(FRAME_HISTORY_MAX, sizeof(FrameDoc));
    if (!f->hist) return;
    if (f->hist_n == 0) replace = false;
    if (!replace) {
        for (int i = f->hist_i + 1; i < f->hist_n; i++) frame_doc_drop(&f->hist[i]);
        f->hist_i = f->hist_n ? f->hist_i + 1 : 0;
        if (f->hist_i == FRAME_HISTORY_MAX) {
            frame_doc_drop(&f->hist[0]);
            memmove(f->hist, f->hist + 1, (FRAME_HISTORY_MAX - 1) * sizeof(FrameDoc));
            f->hist_i--;
        }
        memset(&f->hist[f->hist_i], 0, sizeof(FrameDoc));
        f->hist_n = f->hist_i + 1;
    }
    snprintf(f->hist[f->hist_i].url, sizeof f->hist[f->hist_i].url, "%s", url);
    /* (a replacing document: the entry's key kept, a new id) */
    if (replace) f->hist[f->hist_i].id[0] = 0;
}

static void frame_freeze_children(JSContextHandle ctx, bool frozen);

static void frame_discard_realm(Frame *f) {
    if (!SAFE_VALID(f->ctx)) return;
    frame_mark_dead(f);
    /* (its frames go with it) */
    for (Frame *c = g_frames; c; c = c->next)
        if (c != f && c->parent == f->ctx) frame_discard_realm(c);
    f->dead = false;
    if (f->factory_made) root_value(f->factory, false);
    f->factory_made = false;
    timer_cancel_realm(f->ctx);
    dom_realm_drop(f->ctx);
    gc_remove_root((GCHandle)f->ctx);
    f->ctx = GC_HANDLE_NULL;
    f->doc = DOM_NULL;
}

/* A window's realm, its global set up and its (new) document, before any
 * frame holds it: nothing in it depends on the frame yet. */
static JSContextHandle realm_make(JSRuntimeHandle rt, NodeId *doc) {
    JSContextHandle ctx = JS_NewContext(rt);
    if (!SAFE_VALID(ctx)) return GC_HANDLE_NULL;
    gc_add_root((GCHandle)ctx);
    JS_AddIntrinsicBaseObjects(ctx);
    JS_AddIntrinsicEval(ctx);
    JS_AddIntrinsicRegExp(ctx);
    JS_AddIntrinsicJSON(ctx);
    JS_AddIntrinsicPromise(ctx);
    JS_AddIntrinsicMapSet(ctx);
    JS_AddIntrinsicTypedArrays(ctx);
    JS_AddIntrinsicProxy(ctx);
    JS_AddIntrinsicWeakRef(ctx);
    /* The API installs a new document as the main one: keep the page's. */
    NodeId main_doc = g_dom_document;
    init_browser_api_impl(ctx, JS_GetGlobalObject(ctx));
    *doc = g_dom_document;
    if (*doc) g_dom.realm[dom_slot(*doc)] = dom_realm_index(ctx);
    g_dom_document = main_doc;
    return ctx;
}

/* Realms made ahead, while the main thread waited on the page's document
 * (tab_main.c): the next frames' (YouTube's watch page makes two about:blank
 * ones, ~40 ms each to set up, in the middle of its scripts).  Only for the
 * page realm they were made beside; gone with it (frame_api_reset).
 * CYBER_SPARE_REALMS=0: none. */
#define SPARE_REALMS 8
/* (how many: CYBER_SPARE_REALMS_N, default 6 -- Google Docs makes 7 frames before its load event, the document's
 * ~280 ms wait fits about that many) */
static int spare_cap(void) {
    static int n = -1;
    if (n < 0) { const char *e = getenv("CYBER_SPARE_REALMS_N"); n = e ? atoi(e) : 6; if (n < 0) n = 0; if (n > SPARE_REALMS) n = SPARE_REALMS; }
    return n;
}
static struct { JSContextHandle ctx; NodeId doc; JSRuntimeHandle rt; uint32_t serial; } g_spare[SPARE_REALMS];
static int g_spare_n, g_spare_made;
static bool spare_fits(int i) {
    return SAFE_VALID(g_js_context) && g_spare[i].rt == JS_GetRuntime(g_js_context) &&
           g_spare[i].serial == JS_GetContextSerial(g_js_context) && SAFE_VALID(g_spare[i].ctx);
}
void frame_spare_realms_warm(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("CYBER_SPARE_REALMS"); on = !(e && e[0] == '0'); }
    extern bool page_clock_virtual(void);
    extern bool det_clock_on(void);
    if (!on || g_spare_n >= spare_cap() || g_spare_made >= spare_cap() || !SAFE_VALID(g_js_context)) return;
    if (page_clock_virtual() || det_clock_on()) return;
    NodeId doc = DOM_NULL;
    extern double page_load_trace_clock(void);
    double t0 = page_load_trace_clock();
    JSContextHandle ctx = realm_make(JS_GetRuntime(g_js_context), &doc);
    g_spare_made++;
    if (t0 > 0.0) fprintf(stderr, "[load-trace] %.1f spare realm made: %.1f ms\n", t0, page_load_trace_clock() - t0);
    if (!SAFE_VALID(ctx)) return;
    g_spare[g_spare_n].ctx = ctx;
    g_spare[g_spare_n].doc = doc;
    g_spare[g_spare_n].rt = JS_GetRuntime(g_js_context);
    g_spare[g_spare_n].serial = JS_GetContextSerial(g_js_context);
    g_spare_n++;
}

/* After the load, idle: the spares used are made again (a single-page app's next view makes frames too --
 * YouTube's playlist switch, ~40 ms each in its scripts).  One per call, at most 16 a page.
 * CYBER_SPARE_REFILL=0: not made again. */
bool frame_spare_realms_refill(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("CYBER_SPARE_REFILL"); on = !(e && e[0] == '0'); }
    if (!on || g_spare_n >= 2 || g_spare_made < spare_cap() || g_spare_made >= 16) return false;
    int made = g_spare_made;
    g_spare_made = 0;
    int n0 = g_spare_n;
    frame_spare_realms_warm();
    g_spare_made = made + (g_spare_n > n0 ? 1 : 16);   /* (none made: not tried again) */
    return g_spare_n > n0;
}

extern bool g_frame_blank_sync;
static JSContextHandle frame_new_realm(Frame *f) {
    JSRuntimeHandle rt = JS_GetRuntime(f->parent);
    JSContextHandle ctx = GC_HANDLE_NULL;
    NodeId doc = DOM_NULL;
    while (g_spare_n > 0 && !SAFE_VALID(ctx)) {
        int i = --g_spare_n;
        if (spare_fits(i) && g_spare[i].rt == rt) { ctx = g_spare[i].ctx; doc = g_spare[i].doc; }
        g_spare[i].ctx = GC_HANDLE_NULL;
    }
    extern double page_load_trace_clock(void);
    double t0 = page_load_trace_clock();
    bool spare = SAFE_VALID(ctx);
    if (!spare) ctx = realm_make(rt, &doc);
    if (t0 > 0.0) fprintf(stderr, "[load-trace] %.1f frame realm %s: %.1f ms (%.80s, %s)\n", t0, spare ? "a spare" : "made", page_load_trace_clock() - t0,
                          f->url, g_frame_blank_sync ? "inserted" : g_processing ? "on access or task" : "other");
    if (!SAFE_VALID(ctx)) return GC_HANDLE_NULL;
    f->doc = doc;
    f->ctx = ctx;
    f->unloaded = false;
    /* (its Resource Timing entries: from here, or from before its document's Link header preloads, platform_api.js) */
    {
        extern long g_rt_realm_floor;
        size_t c = http_resource_log_count();
        if (g_rt_realm_floor >= 0 && (size_t)g_rt_realm_floor <= c) c = (size_t)g_rt_realm_floor;
        g_rt_realm_floor = -1;
        JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberRtStart", JS_NewFloat64(ctx, (double)c), JS_PROP_CONFIGURABLE);
    }
    return ctx;
}

/* ---- windows across origins ---- */

#define PAGE_WINDOW 1u

static Frame *frame_of_realm(JSContextHandle ctx) {
    for (Frame *f = g_frames; f; f = f->next) if (SAFE_VALID(f->ctx) && f->ctx == ctx) return f;
    return NULL;
}

/* (whether ctx is a frame's realm, not the page's: page_engine.c resolves its modules through its own import map) */
bool frame_api_is_frame_realm(JSContextHandle ctx) { return frame_of_realm(ctx) != NULL; }

static uint32_t window_id(JSContextHandle ctx) {
    if (ctx == g_js_context) return PAGE_WINDOW;
    Frame *f = frame_of_realm(ctx);
    return f ? f->id : 0;
}

static JSContextHandle window_realm(uint32_t id) {
    if (id == PAGE_WINDOW) return g_js_context;
    for (Frame *f = g_frames; f; f = f->next) if (f->id == id) return SAFE_VALID(f->ctx) ? f->ctx : GC_HANDLE_NULL;
    return GC_HANDLE_NULL;
}

static Frame *frame_of_window(uint32_t id) {
    for (Frame *f = g_frames; f; f = f->next) if (f->id == id) return f;
    return NULL;
}

/* The URL a realm's origin comes from: an about:blank (or about:srcdoc)
 * frame has its creator's (HTML 7.1.5), here its parent's. */
static char *origin_url(JSContextHandle ctx) {
    for (int depth = 0; depth < 32; depth++) {
        char *u = realm_url(ctx);
        Frame *f = strncmp(u, "about:", 6) && strncasecmp(u, "javascript:", 11) ? NULL : frame_of_realm(ctx);
        if (!f || !SAFE_VALID(f->parent)) return u;
        free(u);
        ctx = f->parent;
    }
    return strdup("about:blank");
}

/* A sandboxed frame (without allow-same-origin), or one in one: its realm's
 * origin is its own, like no other. */
static bool realm_opaque(JSContextHandle ctx) {
    for (int depth = 0; depth < 32; depth++) {
        Frame *f = frame_of_realm(ctx);
        if (!f || !SAFE_VALID(f->parent)) return false;
        if (!f->popup && dom_valid(f->iframe)) {
            const char *sb = dom_get_attr_str(f->iframe, "sandbox");
            if (sb) {
                bool allowed = false;
                for (const char *p = sb; *p; ) {
                    while (*p && isspace((unsigned char)*p)) p++;
                    const char *e = p;
                    while (*e && !isspace((unsigned char)*e)) e++;
                    if (e - p == 16 && !strncasecmp(p, "allow-same-origin", 17)) allowed = true;
                    if (e - p == 17 && !strncasecmp(p, "allow-same-origin", 17)) allowed = true;
                    p = e;
                }
                if (!allowed) return true;
            }
        }
        ctx = f->parent;
    }
    return false;
}

/* (a realm's document.domain, set by its document: NULL for none) */
static char g_page_domain[256];
static NodeId g_page_domain_doc;
static const char *realm_domain(JSContextHandle ctx) {
    if (ctx == g_js_context) return g_page_domain_doc && g_page_domain_doc == g_main_doc ? g_page_domain : NULL;
    Frame *f = frame_of_realm(ctx);
    return f && f->domain_doc && f->domain_doc == f->doc ? f->domain : NULL;
}
static bool url_scheme_same(const char *a, const char *b) {
    const char *ca = strchr(a, ':'), *cb = strchr(b, ':');
    return ca && cb && ca - a == cb - b && !strncasecmp(a, b, (size_t)(ca - a));
}

static bool realms_same_origin(JSContextHandle a, JSContextHandle b) {
    if (a == b) return true;
    if (realm_opaque(a) || realm_opaque(b)) return false;
    char *ua = origin_url(a), *ub = origin_url(b);
    bool same = same_origin(ua, ub);
    /* (same origin-domain, HTML 7.1.1: document.domain set to the same on both, the same scheme: let through too;
     * a same-origin pair where one set it is not held apart here) */
    if (!same) {
        const char *da = realm_domain(a), *db = realm_domain(b);
        if (0 && da && db && !strcmp(da, db) && url_scheme_same(ua, ub)) same = true;   /* (off: no origin-keyed agent clusters here to keep it from letting through what engines hold apart) */
    }
    free(ua);
    free(ub);
    return same;
}

static char *realm_origin(JSContextHandle ctx) {
    char *u = origin_url(ctx);
    WUrl w;
    char *o = NULL;
    if (wurl_parse(u, strlen(u), NULL, &w) == 0) {
        o = wurl_origin(&w);
        wurl_free(&w);
    }
    free(u);
    return o ? o : strdup("null");
}

static GCValue window_seen_from(JSContextHandle ctx, uint32_t id);
static void frame_index_define(JSContextHandle ctx);

/* What a realm makes its stand-ins with.  op(kind, id, a, b) is the native
 * side (cross_op); it reaches the factory only, never a global. */
static const char cross_window_js[] =
    "(function (op) {"
    "  var made = new Map();"
    "  function security() {"
    "    var E = typeof DOMException === 'function' ? DOMException : Error;"
    "    return new E('Blocked a frame from accessing a cross-origin frame.', 'SecurityError');"
    "  }"
    "  return function (id) {"
    "    var w = made.get(id);"
    "    if (w) return w;"
    "    w = {};"
    "    var loc = {};"
    "    function go(u) { op(1, id, String(u)); }"
    "    Object.defineProperty(loc, 'href', { set: go, get: function () { throw security(); }, enumerable: true });"
    "    Object.defineProperty(loc, 'replace', { value: go, enumerable: true });"
    "    Object.freeze(loc);"
    "    function self() { return made.get(id) || w; }"
    "    var locProxy = null;"
    "    function nothing() {}"
    "    Object.defineProperties(w, {"
    "      postMessage: { value: function postMessage(message, options) {"
    "        var to = typeof options === 'object' && options !== null ? options.targetOrigin : options;"
    "        if (to === undefined) to = '/';"
    "        var tr = typeof options === 'object' && options !== null && Array.isArray(options.transfer) ? options.transfer : Array.isArray(arguments[2]) ? arguments[2] : [];"
    "        op(0, id, JSON.stringify(message === undefined ? null : message), String(to), tr.filter(function (p) { return typeof MessagePort === 'function' && p instanceof MessagePort; }));"
    "      }, enumerable: true },"
    "      location: { get: function () { return locProxy || loc; }, set: go, enumerable: true },"
    "      window: { get: self, enumerable: true }, self: { get: self, enumerable: true },"
    "      frames: { get: self, enumerable: true },"
    "      parent: { get: function () { return op(2, id); }, enumerable: true },"
    "      top: { get: function () { return op(3, id); }, enumerable: true },"
    "      length: { get: function () { return op(4, id); }, enumerable: true },"
    "      closed: { get: function () { return op(5, id); }, enumerable: true },"
    "      opener: { value: null, enumerable: true },"
    "      close: { value: nothing }, focus: { value: nothing }, blur: { value: nothing }"
    "    });"
    "    Object.freeze(w);"
    /* (HTML 7.2.3.x: across origins only what CrossOriginProperties lists; the rest a SecurityError) */
    "    var guard = function (real, names) {"
    "      var ok = function (k) { return typeof k === 'string' ? names.indexOf(k) >= 0 || /^\\d+$/.test(k) : false; };"
    "      var quiet = function (k) { return k === 'then' || k === Symbol.toStringTag || k === Symbol.hasInstance || k === Symbol.isConcatSpreadable; };"
    "      return new Proxy({}, {"
    "        get: function (t, k) { if (ok(k)) return Reflect.get(real, k); if (quiet(k)) return undefined; throw security(); },"
    "        set: function (t, k, v) { if (k === 'location' || k === 'href') { Reflect.set(real, k, v); return true; } throw security(); },"
    "        has: function (t, k) { if (ok(k) || quiet(k)) return k in real; throw security(); },"
    "        getOwnPropertyDescriptor: function (t, k) {"
    "          if (!ok(k)) { if (quiet(k)) return undefined; throw security(); }"
    "          var d = Object.getOwnPropertyDescriptor(real, k);"
    "          if (!d) return undefined;"
    "          d.configurable = true;"
    "          return d;"
    "        },"
    "        defineProperty: function () { throw security(); },"
    "        deleteProperty: function () { throw security(); },"
    "        ownKeys: function () { return names.filter(function (n) { return n in real; }); },"
    "        getPrototypeOf: function () { return null; },"
    "        setPrototypeOf: function (t, p) { return p === null; },"
    "        preventExtensions: function () { return false; },"
    "        isExtensible: function () { return true; }"
    "      });"
    "    };"
    "    var gloc = guard(loc, ['href', 'replace']);"
    "    var gw = guard(w, ['window', 'self', 'location', 'close', 'closed', 'focus', 'blur', 'frames', 'length', 'top', 'opener', 'parent', 'postMessage']);"
    "    locProxy = gloc;"
    "    made.set(id, gw);"
    "    return gw;"
    "  };"
    "})";

/* A message on its way to a window: delivered by frame_api_process. */
typedef struct Message {
    struct Message *next;
    uint32_t to, from;
    char *json, *target_origin, *origin;
    GCValue ports;      /* (the MessagePorts it transfers: one heap, the objects themselves; rooted) */
    bool has_ports;
} Message;

static Message *g_messages, **g_messages_tail = &g_messages;

static void root_value(GCValue v, bool add);
static void message_free(Message *m) {
    if (m->has_ports) root_value(m->ports, false);
    free(m->json);
    free(m->target_origin);
    free(m->origin);
    free(m);
}

/* A new document in this process (page_engine_reset, the JS heap gone with
 * the last one's realms): no frames, no messages. */
static bool g_tab_nav_pending;
/* (the engine snapshot's: the page's document as a setup left it) */
NodeId frame_api_main_doc(void) { return g_main_doc; }
void frame_api_set_main_doc(NodeId doc) { g_main_doc = doc; }

static void frame_fetch_drop(Frame *f);
void frame_api_reset(void) {
    g_tab_nav_pending = false;
    g_spare_n = g_spare_made = 0;   /* (their heap gone with the page's) */
    while (g_frames) {
        Frame *f = g_frames;
        g_frames = f->next;
        frame_fetch_drop(f);
        free(f->hist);
        free(f->vt_carry);
        free(f);
    }
    while (g_messages) {
        Message *m = g_messages;
        g_messages = m->next;
        message_free(m);
    }
    g_messages_tail = &g_messages;
    g_next_id = 2;
    g_main_factory = JS_UNDEFINED;
    g_main_factory_made = false;
    g_processing = false;
    g_main_doc = DOM_NULL;
}

static GCValue cross_op(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    int32_t kind = 0, id = 0;
    if (argc < 2 || JS_ToInt32(ctx, &kind, argv[0]) || JS_ToInt32(ctx, &id, argv[1])) return JS_UNDEFINED;
    JSContextHandle target = window_realm((uint32_t)id);
    Frame *tf = frame_of_window((uint32_t)id);
    switch (kind) {
    case 0: {                                   /* postMessage(json, targetOrigin) */
        if (argc < 4 || !SAFE_VALID(target)) return JS_UNDEFINED;
        const char *json = JS_ToCString(ctx, argv[2]), *to = JS_ToCString(ctx, argv[3]);
        Message *m = (Message *)calloc(1, sizeof(*m));
        if (m && json && to) {
            m->to = (uint32_t)id;
            m->from = window_id(ctx);
            m->json = strdup(json);
            m->target_origin = strdup(to);
            m->origin = realm_origin(ctx);
            if (argc > 4 && JS_IsArray(ctx, argv[4])) { m->ports = argv[4]; m->has_ports = true; root_value(m->ports, true); }
            *g_messages_tail = m;
            g_messages_tail = &m->next;
        } else {
            free(m);
        }
        if (json) JS_FreeCString(ctx, json);
        if (to) JS_FreeCString(ctx, to);
        return JS_UNDEFINED;
    }
    case 1: {                                   /* location = url: a frame navigates */
        if (argc < 3 || !tf || !SAFE_VALID(tf->parent)) return JS_UNDEFINED;
        const char *u = JS_ToCString(ctx, argv[2]);
        if (!u) return JS_EXCEPTION;
        char *base = realm_url(ctx);
        char *abs = wurl_resolve(base, u);
        free(base);
        snprintf(tf->url, sizeof(tf->url), "%s", abs ? abs : u);
        frame_referrer_from(tf, ctx);
        tf->state = FRAME_PENDING;
        free(abs);
        JS_FreeCString(ctx, u);
        return JS_UNDEFINED;
    }
    case 2:                                     /* parent */
    case 3: {                                   /* top */
        if (!tf) return window_seen_from(ctx, PAGE_WINDOW);         /* the page is its own */
        if (kind == 3) return window_seen_from(ctx, PAGE_WINDOW);
        return window_seen_from(ctx, window_id(tf->parent));
    }
    case 4: {                                   /* length: its frames */
        int n = 0;
        for (Frame *f = g_frames; f; f = f->next) if (SAFE_VALID(target) && f->parent == target) n++;
        return JS_NewInt32(ctx, n);
    }
    case 5: {                                   /* closed */
        Frame *sf = SAFE_VALID(target) ? frame_of_realm(target) : NULL;
        return SAFE_VALID(target) && !(sf && sf->coop_severed) ? JS_FALSE : JS_TRUE;
    }
    }
    return JS_UNDEFINED;
}

/* Window id as realm ctx may see it: itself if same-origin, else a
 * stand-in made in ctx. */
static bool g_want_alias;   /* (window_seen_from for a message's source: a popup's kept first window) */
static GCValue window_seen_from(JSContextHandle ctx, uint32_t id) {
    JSContextHandle target = window_realm(id);
    if (!id || !SAFE_VALID(target)) return JS_NULL;
    Frame *sev_ = frame_of_realm(target);
    /* (the window a popup's opener got stays the one it sees, HTML's WindowProxy: a message's source) */
    if (g_want_alias && sev_ && !sev_->coop_severed && sev_->alias_ctx && SAFE_VALID(sev_->alias_ctx) && ctx != target && ctx != sev_->alias_ctx &&
        SAFE_VALID(sev_->parent) && (ctx == sev_->parent || realms_same_origin(ctx, sev_->parent))) return sev_->alias_win;
    if (realms_same_origin(ctx, target) && !(sev_ && sev_->coop_severed)) return JS_GetGlobalObject(target);
    GCValue *factory;
    bool *made;
    Frame *own = frame_of_realm(ctx);
    if (ctx == g_js_context) { factory = &g_main_factory; made = &g_main_factory_made; }
    else if (own) { factory = &own->factory; made = &own->factory_made; }
    else return JS_NULL;
    if (!*made) {
        GCValue mk = JS_Eval(ctx, cross_window_js, sizeof(cross_window_js) - 1, "<cross_window>", JS_EVAL_TYPE_GLOBAL);
        if (!JS_IsFunction(ctx, mk)) { JS_GetException(ctx); return JS_NULL; }
        GCValue op = JS_NewCFunction(ctx, cross_op, "op", 4);
        GCValue f = JS_Call(ctx, mk, JS_UNDEFINED, 1, &op);
        if (!JS_IsFunction(ctx, f)) { JS_GetException(ctx); return JS_NULL; }
        *factory = f;
        root_value(f, true);
        *made = true;
    }
    GCValue arg = JS_NewInt32(ctx, (int32_t)id);
    GCValue w = JS_Call(ctx, *factory, JS_UNDEFINED, 1, &arg);
    if (JS_IsException(w)) { JS_GetException(ctx); return JS_NULL; }
    return w;
}

GCValue frame_window_of(JSContextHandle ctx, uint32_t id) {
    return window_seen_from(ctx, id);
}

static const char deliver_js[] =
    "(function (json, origin, source, ports) {"
    "  var data = null;"
    "  try { data = JSON.parse(json); } catch (e) {}"
    "  var ME = typeof MessageEvent === 'function' ? MessageEvent : null;"
    "  var ev = ME ? new ME('message', { data: data, origin: origin, source: source, ports: Array.isArray(ports) ? ports : [] }) : new Event('message');"
    "  if (!ME) { ev.data = data; ev.origin = origin; ev.source = source; }"
    "  dispatchEvent(ev);"
    "})";

/* Deliver the messages queued so far; a message to a window that is gone,
 * or whose origin isn't the one the sender named, is dropped. */
static int deliver_messages(void) {
    Message *list = g_messages;
    g_messages = NULL;
    g_messages_tail = &g_messages;
    int n = 0;
    while (list) {
        Message *m = list;
        list = m->next;
        JSContextHandle ctx = window_realm(m->to);
        if (SAFE_VALID(ctx)) {
            char *origin = realm_origin(ctx);
            bool to_ok = !strcmp(m->target_origin, "*") ||
                         (!strcmp(m->target_origin, "/") ? !strcmp(origin, m->origin)
                                                         : !strcmp(m->target_origin, origin));
            free(origin);
            if (to_ok) {
                GCValue fn = JS_Eval(ctx, deliver_js, sizeof(deliver_js) - 1, "<message>", JS_EVAL_TYPE_GLOBAL);
                if (JS_IsFunction(ctx, fn)) {
                    g_want_alias = true;
                    GCValue src = window_seen_from(ctx, m->from);
                    g_want_alias = false;
                    GCValue args[4] = { JS_NewString(ctx, m->json), JS_NewString(ctx, m->origin), src, m->has_ports ? m->ports : JS_UNDEFINED };
                    GCValue r = JS_Call(ctx, fn, JS_UNDEFINED, 4, args);
                    if (JS_IsException(r)) JS_GetException(ctx);
                } else if (JS_IsException(fn)) {
                    JS_GetException(ctx);
                }
                n++;
            }
        }
        message_free(m);
    }
    return n;
}

static const char frame_window_js[] =
    "(function (url, parent, top, frameElement, opener, features) {"
    "  var w = globalThis;"
    "  if (w.location) { w.__cyberLocationInit = true; try { w.location.href = url; } finally { w.__cyberLocationInit = false; } }"
    "  if (document) {"
    "                  try { document.baseURI = w.location.href; } catch (e) {} }"
    "  function ro(name, v) { Object.defineProperty(w, name, { value: v, configurable: true, writable: false }); }"
    "  ro('parent', opener ? w : parent); ro('top', opener ? w : top || parent); ro('frameElement', frameElement);"
    "  if (opener) {"
    /* (a popup's size is script's to set) */
    "    var sizeTo = function (x, y) {"
    "      forced.width = Math.max(1, Math.floor(Number(x)) || 1);"
    "      forced.height = Math.max(1, Math.floor(Number(y)) || 1);"
    "      w.setTimeout(function () { w.__cyberFrameResized(false); }, 0);"
    "    };"
    "    Object.defineProperty(w, 'resizeTo', { value: function resizeTo(x, y) { sizeTo(x, y); }, configurable: true, writable: true });"
    "    Object.defineProperty(w, 'resizeBy', { value: function resizeBy(x, y) { sizeTo(w.innerWidth + Number(x), w.innerHeight + Number(y)); }, configurable: true, writable: true });"
    "    Object.defineProperty(w, 'opener', { value: opener, configurable: true, writable: true });"
    "    Object.defineProperty(w, 'close', { value: function close() { w.__cyberFrameClose(); }, configurable: true, writable: true });"
    "  }"
    "  function px(v) { var n = parseFloat(v); return isFinite(n) ? n : NaN; }"
    /* (whether its element is rendered, and its box below: looked at when first asked, not here -- each look a layout
     *  of the parent, and Google Docs makes ~7 frames in the middle of its scripts) */
    "  var hidden;"
    "  function isHidden() {"
    "    if (hidden === undefined) hidden = !!frameElement && !!frameElement.ownerDocument && !!frameElement.getClientRects && !frameElement.getClientRects().length;"
    "    return hidden;"
    "  }"
    "  var forced = {};"
    /* (window.open's features: its size, its place, and whether it is a popup, its bars hidden) */
    "  if (typeof features === 'string') {"
    "    var tok = {}, p = 0, s = features, sep = function (c) { return c === ' ' || c === '\\t' || c === '\\n' || c === '\\f' || c === '\\r' || c === '=' || c === ','; };"
    "    while (p < s.length) {"
    "      var nm = '', vl = '';"
    "      while (p < s.length && sep(s[p])) p++;"
    "      while (p < s.length && !sep(s[p])) nm += s[p++];"
    "      nm = nm.toLowerCase(); nm = { screenx: 'left', screeny: 'top', innerwidth: 'width', innerheight: 'height' }[nm] || nm;"
    "      while (p < s.length && s[p] !== '=') { if (s[p] === ',' || !sep(s[p])) break; p++; }"
    "      if (p < s.length && sep(s[p])) {"
    "        while (p < s.length && sep(s[p])) { if (s[p] === ',') break; p++; }"
    "        while (p < s.length && !sep(s[p])) vl += s[p++];"
    "      }"
    "      if (nm) tok[nm] = vl;"
    "    }"
    "    var int = function (v) { var m = /^[\\t\\n\\f\\r ]*([-+]?\\d+)/.exec(v); return m ? parseInt(m[1], 10) : null; };"
    "    var bool = function (v) { if (v === '' || /^(yes|true)$/i.test(v)) return true; var n = int(v); return n !== null && n !== 0; };"
    "    var isSet = function (k, d) { return Object.prototype.hasOwnProperty.call(tok, k) ? bool(tok[k]) : d; };"
    "    var popup = false;"
    "    if (Object.keys(tok).length) {"
    "      if (Object.prototype.hasOwnProperty.call(tok, 'split') && bool(tok.split)) popup = false;"
    "      else if (Object.prototype.hasOwnProperty.call(tok, 'popup')) popup = bool(tok.popup);"
    "      else popup = (!isSet('location', false) && !isSet('toolbar', false)) || !isSet('menubar', false) || !isSet('resizable', true) || !isSet('scrollbars', false) || !isSet('status', false);"
    "    }"
    "    if ((Object.prototype.hasOwnProperty.call(tok, 'noopener') && bool(tok.noopener)) || (Object.prototype.hasOwnProperty.call(tok, 'noreferrer') && bool(tok.noreferrer))) popup = false;"
    "    Object.defineProperty(w, '__cyberIsPopup', { value: popup, configurable: true });"
    "    var wv = 'width' in tok ? int(tok.width) : null, hv = 'height' in tok ? int(tok.height) : null;"
    "    if (wv !== null) forced.width = Math.max(100, wv);"
    "    if (hv !== null) forced.height = Math.max(100, hv);"
    /* (a popup without a size of its own, or an unparsable one: as 0, the least there is) */
    "    if (popup && wv === null) forced.width = 100;"
    "    if (popup && hv === null) forced.height = 100;"
    "    var lv = 'left' in tok ? int(tok.left) : null, tv = 'top' in tok ? int(tok.top) : null;"
    "    if (lv !== null || tv !== null) {"
    "      var sx = lv !== null ? Math.max(0, lv) : 0, sy = tv !== null ? Math.max(0, tv) : 0;"
    "      ['screenX', 'screenLeft'].forEach(function (k) { Object.defineProperty(w, k, { get: function () { return sx; }, configurable: true }); });"
    "      ['screenY', 'screenTop'].forEach(function (k) { Object.defineProperty(w, k, { get: function () { return sy; }, configurable: true }); });"
    "    }"
    "  }"
    /* (its element's content box, as of the parent's last look: a style sheet
     * may size it.  What is on the element itself counts at once) */
    "  var box;"
    "  function theBox() {"
    "    if (!box) { box = {}; if (frameElement && !isHidden()) { box.width = frameElement.clientWidth; box.height = frameElement.clientHeight; } }"
    "    return box;"
    "  }"
    "  function size(dim, attr, dflt) {"
    "    var f = frameElement, n = NaN;"
    "    if (isHidden()) return 0;"
    "    if (forced[dim] !== undefined) return forced[dim];"
    "    if (f) { n = px(f.style && f.style[dim]); if (isNaN(n)) n = px(f.getAttribute(attr)); }"
    "    if (!isNaN(n)) return Math.round(n);"
    "    if (theBox()[dim] > 0) return box[dim];"
    "    return opener ? (dim === 'width' ? opener.innerWidth : opener.innerHeight) : dflt;"
    "  }"
    "  Object.defineProperty(w, 'innerWidth', { get: function () { return size('width', 'width', 300); }, configurable: true });"
    "  Object.defineProperty(w, 'innerHeight', { get: function () { return size('height', 'height', 150); }, configurable: true });"
    "  Object.defineProperty(w, 'outerWidth', { get: function () { return w.innerWidth; }, configurable: true });"
    "  Object.defineProperty(w, 'outerHeight', { get: function () { return w.innerHeight; }, configurable: true });"
    /* (its element's size changed: a resize at it, frame_api_resize_tick) */
    /* (the size a resize is told from: the first one asked or reported) */
    "  var lastW, lastH;"
    "  var zoom = 1, lastZ = 1, parentRatio = (parent && (function () { try { return parent.devicePixelRatio; } catch (e) { return 0; } })()) || 1;"
    "  Object.defineProperty(w, 'devicePixelRatio', { configurable: true, enumerable: true, get: function () { return parentRatio * zoom; } });"
    "  Object.defineProperty(w, '__cyberFrameResized', { configurable: true, value: function (nowHidden, boxW, boxH, z, quiet) {"
    "    if (nowHidden !== undefined) hidden = nowHidden;"
    "    if (z > 0) zoom = z;"
    "    if (!box && (boxW > 0 || boxH > 0)) box = {};"
    "    if (boxW > 0) box.width = boxW / zoom;"
    "    if (boxH > 0) box.height = boxH / zoom;"
    /* (only its size, for a style asked after now: the resize comes in its turn) */
    "    if (quiet) return;"
    "    var a = w.innerWidth, b = w.innerHeight;"
    "    if (lastW === undefined) { lastW = a; lastH = b; lastZ = zoom; return; }"
    "    if (a === lastW && b === lastH && zoom === lastZ) return;"
    "    lastW = a; lastH = b; lastZ = zoom;"
    /* (CSS View Transitions: a new size ends the one running) */
    "    if (w.document && w.document.__cyberViewTransition) w.document.__cyberViewTransition.skipTransition();"
    "    w.dispatchEvent(new w.Event('resize'));"
    "    return true;"
    "  } });"
    /* (a frame's location navigates it; a fragment alone doesn't) */
    "  var loc = w.location, hd = loc && Object.getOwnPropertyDescriptor(loc, 'href'), nav = w.__cyberFrameNavigate;"
    "  if (hd && hd.set && hd.configurable && nav) {"
    "    var go = function (u) { u = String(u);"
    "      if (/[^\\x00-\\x7f]/.test(u) && w.__cyberLegacyQuery && w.document && w.document.characterSet && !/^utf-8$/i.test(w.document.characterSet)) {"
    "        var lq = w.__cyberLegacyQuery(u, w.document.characterSet); if (lq) u = lq; }"
    "      if (!nav(u)) hd.set.call(loc, u); };"
    "    Object.defineProperty(loc, 'href', { get: hd.get, set: go, enumerable: true, configurable: true });"
    "    ['assign', 'replace'].forEach(function (k) {"
    "      Object.defineProperty(loc, k, { value: function (u) { go(u); }, enumerable: true, configurable: true, writable: true });"
    "    });"
    "    Object.defineProperty(loc, 'reload', { value: function reload() { nav(String(hd.get.call(loc)), true); }, enumerable: true, configurable: true, writable: true });"
    "  }"
    "})";

/* The frame's window: its location, its place among windows (parent, top,
 * frameElement: stand-ins and null across origins) and a viewport the
 * iframe's size. */
/* (speculation rules prefetches, js_prefetch's: a navigation's frame_load takes its own, once) */
typedef struct { char url[2048]; char final_url[2048]; HttpBuffer buf; bool full; } Prefetched;
static Prefetched g_prefetched[16];
static int g_prefetched_next;
/* (No-Vary-Search, the response's: which query parameters a URL may differ in and still be served it) */
typedef struct { char k[128], v[256]; } NvsPair;
static void nvs_decode(const char *s, size_t n, char *out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; i < n && o + 1 < cap; i++) {
        if (s[i] == '+') out[o++] = ' ';
        else if (s[i] == '%' && i + 2 < n && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
            char hx[3] = { s[i + 1], s[i + 2], 0 };
            out[o++] = (char)strtol(hx, NULL, 16);
            i += 2;
        } else out[o++] = s[i];
    }
    out[o] = 0;
}
static int nvs_pairs(const char *url, NvsPair *out, int max) {
    const char *q = strchr(url, '?');
    int n = 0;
    if (!q) return 0;
    for (const char *p = q + 1; *p && n < max; ) {
        const char *e = strchr(p, '&');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len) {
            const char *eq = memchr(p, '=', len);
            nvs_decode(p, eq ? (size_t)(eq - p) : len, out[n].k, sizeof out[n].k);
            if (eq) nvs_decode(eq + 1, len - (size_t)(eq + 1 - p), out[n].v, sizeof out[n].v); else out[n].v[0] = 0;
            n++;
        }
        if (!e) break;
        p = e + 1;
    }
    return n;
}
/* (an inner list's strings: ("a" "b") into names, their count) */
static int nvs_list(const char *v, char names[][128], int max) {
    int n = 0;
    const char *p = strchr(v, '(');
    if (!p) return 0;
    for (p++; *p && *p != ')' && n < max; ) {
        while (*p == ' ') p++;
        if (*p != '"') break;
        const char *e = strchr(p + 1, '"');
        if (!e) break;
        size_t l = (size_t)(e - p - 1);
        if (l >= 128) l = 127;
        memcpy(names[n], p + 1, l);
        names[n][l] = 0;
        n++;
        p = e + 1;
    }
    return n;
}
static int nvs_cmp(const void *a, const void *b) { return strcmp(((const NvsPair *)a)->k, ((const NvsPair *)b)->k); }
static bool nvs_has(char names[][128], int n, const char *k) { for (int i = 0; i < n; i++) if (!strcmp(names[i], k)) return true; return false; }
static void nvs_filter(NvsPair *ps, int *n, bool all, char names[][128], int nn, char exc[][128], int ne, bool order) {
    int o = 0;
    for (int i = 0; i < *n; i++) {
        bool drop = all ? !nvs_has(exc, ne, ps[i].k) : nvs_has(names, nn, ps[i].k);
        if (!drop) ps[o++] = ps[i];
    }
    *n = o;
    if (order) {
        /* (stable by key: insertion sort) */
        for (int i = 1; i < o; i++) { NvsPair t = ps[i]; int j = i - 1; while (j >= 0 && nvs_cmp(&ps[j], &t) > 0) { ps[j + 1] = ps[j]; j--; } ps[j + 1] = t; }
    }
}
static bool nvs_equivalent(const char *a, const char *b, const char *hdr) {
    const char *qa = strchr(a, '?'), *qb = strchr(b, '?');
    size_t la = qa ? (size_t)(qa - a) : strlen(a), lb = qb ? (size_t)(qb - b) : strlen(b);
    if (la != lb || strncmp(a, b, la)) return false;
    bool all = false, order = false;
    static char names[32][128], exc[32][128];
    int nn = 0, ne = 0;
    for (const char *p = hdr; p && *p; ) {
        while (*p == ' ' || *p == ',') p++;
        if (!strncasecmp(p, "params", 6) && (p[6] == ',' || p[6] == 0 || p[6] == ' ' || p[6] == ';')) all = true;
        else if (!strncasecmp(p, "params=?1", 9)) all = true;
        else if (!strncasecmp(p, "params=?0", 9)) all = false;
        else if (!strncasecmp(p, "params=(", 8)) nn = nvs_list(p + 7, names, 32);
        else if (!strncasecmp(p, "except=(", 8)) ne = nvs_list(p + 7, exc, 32);
        else if (!strncasecmp(p, "key-order", 9) && strncasecmp(p, "key-order=?0", 12)) order = true;
        const char *par = strchr(p, '(');
        const char *com = strchr(p, ',');
        if (par && com && par < com) { const char *cl = strchr(par, ')'); com = cl ? strchr(cl, ',') : NULL; }
        p = com ? com + 1 : NULL;
    }
    if (!all && ne) return false;           /* (except without params: an invalid header, Vary on all) */
    static NvsPair pa[64], pb[64];
    int na = nvs_pairs(a, pa, 64), nb = nvs_pairs(b, pb, 64);
    nvs_filter(pa, &na, all, names, nn, exc, ne, order);
    nvs_filter(pb, &nb, all, names, nn, exc, ne, order);
    if (na != nb) return false;
    for (int i = 0; i < na; i++) if (strcmp(pa[i].k, pb[i].k) || strcmp(pa[i].v, pb[i].v)) return false;
    return true;
}
static void nvs_header(const HttpBuffer *b, char *out, size_t cap) {
    out[0] = 0;
    const char *h = b->headers;
    if (!h) return;
    for (const char *p = h; *p; ) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len > 15 && !strncasecmp(p, "no-vary-search:", 15)) {
            const char *v = p + 15;
            while (*v == ' ' || *v == '\t') v++;
            size_t l = (size_t)(p + len - v);
            while (l && (v[l - 1] == '\r' || v[l - 1] == ' ')) l--;
            if (l >= cap) l = cap - 1;
            memcpy(out, v, l);
            out[l] = 0;
            return;
        }
        if (!e) break;
        p = e + 1;
    }
}
static Prefetched *prefetched_for(const char *url) {
    char u[2048];
    snprintf(u, sizeof u, "%s", url);
    char *h = strchr(u, '#');
    if (h) *h = 0;
    for (int i = 0; i < 16; i++) if (g_prefetched[i].full && !strcmp(g_prefetched[i].url, u)) return &g_prefetched[i];
    for (int i = 0; i < 16; i++) {
        if (!g_prefetched[i].full) continue;
        char nvs[512];
        nvs_header(&g_prefetched[i].buf, nvs, sizeof nvs);
        if (nvs[0] && nvs_equivalent(g_prefetched[i].url, u, nvs)) return &g_prefetched[i];
    }
    return NULL;
}
/* (the document that begins a navigation of f: its URL, the next document's referrer's source) */
static void frame_referrer_from(Frame *f, JSContextHandle initiator) {
    f->referrer[0] = 0;
    f->initpol[0] = 0;
    f->init_origin[0] = 0;
    /* (a new navigation: no POST body of an earlier one) */
    free(f->post_body);
    f->post_body = NULL;
    f->post_len = 0;
    if (!SAFE_VALID(initiator)) return;
    { char *o_ = realm_origin(initiator); if (o_) { snprintf(f->init_origin, sizeof f->init_origin, "%s", o_); free(o_); } }
    char *u = realm_url(initiator);
    if (!u) return;
    char *h = strchr(u, '#');
    if (h) *h = 0;
    snprintf(f->referrer, sizeof f->referrer, "%s", u);
    free(u);
    /* (the policy: fetch.js __cyberReferrerInfo, of the iframe when its parent navigates it, else of the document) */
    GCValue g = JS_GetGlobalObject(initiator);
    GCValue fn = JS_GetPropertyStr(initiator, g, "__cyberReferrerInfo");
    if (!JS_IsFunction(initiator, fn)) return;
    GCValue el = initiator == f->parent && !f->popup && dom_valid(f->iframe) ? dom_js(initiator, f->iframe) : JS_UNDEFINED;
    /* (a hyperlink that targets it: the link's referrerpolicy, dom_events.js __cyberNavEl) */
    GCValue hint = JS_GetPropertyStr(initiator, g, "__cyberNavEl");
    if (JS_IsObject(hint)) el = hint;
    GCValue r = JS_Call(initiator, fn, JS_UNDEFINED, 1, &el);
    if (JS_IsException(r)) { JS_GetException(initiator); return; }
    const char *s = JS_IsString(r) ? JS_ToCString(initiator, r) : NULL;
    if (!s) return;
    const char *bar = strchr(s, '|');
    if (bar && (size_t)(bar - s) < sizeof f->initpol) {
        memcpy(f->initpol, s, (size_t)(bar - s));
        f->initpol[bar - s] = 0;
        /* (an opaque or local document: no referrer) */
        if (!strcmp(bar + 1, "-")) f->referrer[0] = 0;
    }
    JS_FreeCString(initiator, s);
}

/* (the referrer a request to target gets of ref by policy pol: Referrer Policy "determine request's referrer",
 * a URL over 4096 bytes its origin) */
static void referrer_for(const char *ref, const char *target, const char *pl, char *out, size_t cap) {
    out[0] = 0;
    if (!ref[0] || (strncasecmp(ref, "http:", 5) && strncasecmp(ref, "https:", 6)) || !strcmp(pl, "no-referrer")) return;
    bool same = same_origin(ref, target);
    bool down = !strncasecmp(ref, "https:", 6) && !strncasecmp(target, "http:", 5);
    WUrl w;
    char *orig = NULL;
    if (wurl_parse(ref, strlen(ref), NULL, &w) == 0) { orig = wurl_origin(&w); wurl_free(&w); }
    char full[8192];
    if (strlen(ref) > 4096 && orig) snprintf(full, sizeof full, "%s/", orig); else snprintf(full, sizeof full, "%s", ref);
    if (!strcmp(pl, "unsafe-url")) snprintf(out, cap, "%s", full);
    else if (!strcmp(pl, "origin")) { if (orig) snprintf(out, cap, "%s/", orig); }
    else if (!strcmp(pl, "same-origin")) { if (same) snprintf(out, cap, "%s", full); }
    else if (!strcmp(pl, "no-referrer-when-downgrade")) { if (!down) snprintf(out, cap, "%s", full); }
    else if (!strcmp(pl, "strict-origin")) { if (!down && orig) snprintf(out, cap, "%s/", orig); }
    else if (!strcmp(pl, "origin-when-cross-origin")) { if (same) snprintf(out, cap, "%s", full); else if (orig) snprintf(out, cap, "%s/", orig); }
    else { if (same) snprintf(out, cap, "%s", full); else if (!down && orig) snprintf(out, cap, "%s/", orig); }
    free(orig);
}
/* (the URL the frame's last navigation asked for, before its redirects) */
static char g_frame_req_url[8192];

/* (document.referrer, by strict-origin-when-cross-origin or the iframe's referrerpolicy: the URL, its origin, or "") */
static void frame_set_document_referrer(Frame *f) {
    if (!SAFE_VALID(f->ctx)) return;
    const char *ref = f->referrer;
    char out[8192] = "";
    const char *pol = f->initpol[0] ? f->initpol : !f->popup && dom_valid(f->iframe) ? dom_get_attr_str(f->iframe, "referrerpolicy") : NULL;
    char pl[40] = "";
    if (pol) { size_t i = 0; for (; pol[i] && i + 1 < sizeof pl; i++) pl[i] = (char)tolower((unsigned char)pol[i]); pl[i] = 0; }
    /* (the first request's, then again for where its redirects ended) */
    const char *first = g_frame_req_url[0] ? g_frame_req_url : f->url;
    referrer_for(ref, first, pl, out, sizeof out);
    if (out[0] && strcmp(first, f->url)) {
        char again[8192];
        referrer_for(out, f->url, pl, again, sizeof again);
        snprintf(out, sizeof out, "%s", again);
    }
    g_frame_req_url[0] = 0;
    GCValue doc = JS_GetPropertyStr(f->ctx, JS_GetGlobalObject(f->ctx), "document");
    if (JS_IsObject(doc)) { extern void dom_doc_set(JSContextHandle ctx, GCValue doc, const char *k, GCValue v); dom_doc_set(f->ctx, doc, "referrer", JS_NewString(f->ctx, out)); }
}

static void frame_setup_window(Frame *f) {
    JSContextHandle ctx = f->ctx;
    GCValue win = JS_GetGlobalObject(ctx);
    GCValue loc = JS_GetPropertyStr(ctx, win, "location");
    if (JS_IsObject(loc)) JS_SetPropertyStr(ctx, loc, "href", JS_NewString(ctx, f->url));
    bool same = realms_same_origin(ctx, f->parent);
    GCValue parent_win = window_seen_from(ctx, window_id(f->parent));
    GCValue top = window_seen_from(ctx, PAGE_WINDOW);
    GCValue iframe = same && !f->popup ? dom_js(f->parent, f->iframe) : JS_NULL;
    GCValue setup = JS_Eval(ctx, frame_window_js, sizeof(frame_window_js) - 1, "<frame_window>",
                            JS_EVAL_TYPE_GLOBAL);
    /* (a popup's first window, what its opener holds: the source of what this one posts, dom_events.js) */
    if (f->alias_ctx && f->alias_ctx != ctx && SAFE_VALID(f->alias_ctx))
        JS_DefinePropertyValueStr(ctx, win, "__cyberSelfAlias", f->alias_win, JS_PROP_CONFIGURABLE);
    /* (what the last document here opted into, for pagereveal) */
    JS_DefinePropertyValueStr(ctx, win, "__cyberOldOptIn", JS_NewBool(ctx, f->view_transition), JS_PROP_CONFIGURABLE);
    if (f->vt_carry) {
        JS_DefinePropertyValueStr(ctx, win, "__cyberVtCarry", JS_NewString(ctx, f->vt_carry), JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
        free(f->vt_carry);
        f->vt_carry = NULL;
    }
    if (JS_IsFunction(ctx, setup)) {
        GCValue args[6] = { JS_NewString(ctx, f->url), parent_win, top, iframe, f->popup ? parent_win : JS_NULL,
                            f->popup ? JS_NewString(ctx, f->features) : JS_UNDEFINED };
        GCValue r = JS_Call(ctx, setup, JS_UNDEFINED, 6, args);
        if (JS_IsException(r)) JS_GetException(ctx);
    } else if (JS_IsException(setup)) {
        JS_GetException(ctx);
    }
    /* (no opener: no one to ask, nor to be seen by; the window's own size) */
    if (f->noopener) {
        JS_DefinePropertyValueStr(ctx, win, "opener", JS_NULL, JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
        GCValue fn = JS_GetPropertyStr(ctx, win, "__cyberFrameResized");
        GCValue a[3] = { JS_FALSE, JS_NewFloat64(ctx, 800), JS_NewFloat64(ctx, 600) };
        if (JS_IsFunction(ctx, fn) && JS_IsException(JS_Call(ctx, fn, JS_UNDEFINED, 3, a))) JS_GetException(ctx);
    }
    /* (no frameElement to measure across origins: the parent's layout says) */
    if (!same && !f->popup && dom_valid(f->iframe) && SAFE_VALID(f->parent)) {
        double bw = 0, bh = 0;
        layout_api_update(f->parent);
        if (layout_query_valid() && layout_query_content_size(f->iframe, &bw, &bh) && bw > 0 && bh > 0) {
            GCValue fn = JS_GetPropertyStr(ctx, win, "__cyberFrameResized");
            GCValue a[3] = { JS_FALSE, JS_NewFloat64(ctx, bw), JS_NewFloat64(ctx, bh) };
            if (JS_IsFunction(ctx, fn) && JS_IsException(JS_Call(ctx, fn, JS_UNDEFINED, 3, a))) JS_GetException(ctx);
        }
    }
}

static void frame_fire(JSContextHandle ctx, GCValue target, const char *type) {
    /* (beforeunload: a BeforeUnloadEvent, cancelable) */
    bool bu = !strcmp(type, "beforeunload");
    GCValue ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), bu ? "BeforeUnloadEvent" : "Event");
    if (bu && !JS_IsFunction(ctx, ctor)) { bu = false; ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "Event"); }
    if (!JS_IsFunction(ctx, ctor) || !JS_IsObject(target)) return;
    GCValue args[2] = { JS_NewString(ctx, type), JS_UNDEFINED };
    if (bu) { args[1] = JS_NewObject(ctx); JS_SetPropertyStr(ctx, args[1], "cancelable", JS_TRUE); }
    GCValue ev = JS_CallConstructor(ctx, ctor, bu ? 2 : 1, args);
    if (!JS_IsObject(ev)) { JS_GetException(ctx); return; }
    /* (the user agent's: trusted) */
    GCValue tr = !strcmp(type, "load") ? JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyberDispatchTrusted") : JS_UNDEFINED;   /* (not while a realm goes: unload and the rest native) */
    if (JS_IsFunction(ctx, tr)) {
        GCValue a2[2] = { target, ev };
        if (JS_IsException(JS_Call(ctx, tr, JS_UNDEFINED, 2, a2))) JS_GetException(ctx);
        return;
    }
    js_event_target_dispatchEvent(ctx, target, 1, &ev);
}

/* The MIME type of a response's Content-Type (lower-cased; "" if none). */
/* (a MIME type's token characters, MIME Sniffing "HTTP token code point") */
static bool mime_tok(char c) {
    return c > 32 && c < 127 && !strchr("()<>@,;:\\\"/[]?={}", c);
}
/* The response's MIME type by Fetch "extract a MIME type": every Content-Type header's values joined (", "), split on
 * commas outside quotes; the last that parses (and is not * / *) wins, its charset that value's, or, the essence the
 * same, the one before's. out its essence, cs (when given) its charset ("" none). */
static void response_mime_cs(const char *headers, char *out, size_t cap, char *cs, size_t cscap) {
    out[0] = 0;
    if (cs && cscap) cs[0] = 0;
    if (!headers) return;
    /* (the joined values) */
    size_t total = 0;
    for (const char *p = headers; *p; p++)
        if ((p == headers || p[-1] == '\n') && !strncasecmp(p, "content-type:", 13)) { const char *e = p + 13; while (*e && *e != '\r' && *e != '\n') e++; total += (size_t)(e - p) + 2; }
    if (!total) return;
    char *all = (char *)malloc(total + 1);
    if (!all) return;
    size_t an = 0;
    for (const char *p = headers; *p; p++) {
        if (!((p == headers || p[-1] == '\n') && !strncasecmp(p, "content-type:", 13))) continue;
        const char *v = p + 13, *e = v;
        while (*e && *e != '\r' && *e != '\n') e++;
        while (v < e && (*v == ' ' || *v == '\t')) v++;
        const char *ve = e;
        while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) ve--;
        if (an) { all[an++] = ','; all[an++] = ' '; }
        memcpy(all + an, v, (size_t)(ve - v));
        an += (size_t)(ve - v);
    }
    all[an] = 0;
    char essence[128] = "", charset[64] = "";
    const char *q = all, *e = all + an;
    while (q <= e) {
        const char *seg = q;
        bool inq = false;
        while (q < e && (inq || *q != ',')) { if (*q == '"') inq = !inq; else if (*q == '\\' && inq && q + 1 < e) q++; q++; }
        const char *se = q;
        q++;
        while (seg < se && (*seg == ' ' || *seg == '\t')) seg++;
        const char *te = seg;
        while (te < se && mime_tok(*te)) te++;
        if (te == seg || te >= se || *te != '/') continue;
        const char *st = te + 1, *ste = st;
        while (ste < se && mime_tok(*ste)) ste++;
        if (ste == st) continue;
        const char *after = ste;
        while (after < se && (*after == ' ' || *after == '\t')) after++;
        if (after < se && *after != ';') continue;
        size_t n = (size_t)(ste - seg);
        if (n == 3 && !strncmp(seg, "*/*", 3)) continue;
        if (n + 1 > sizeof essence || n + 1 > cap) continue;
        char ess[128];
        for (size_t k = 0; k < n; k++) ess[k] = (char)(seg[k] >= 'A' && seg[k] <= 'Z' ? seg[k] + 32 : seg[k]);
        ess[n] = 0;
        /* (its parameters: the first charset) */
        char pcs[64] = "";
        bool have = false;
        const char *pp = after;
        while (pp < se && *pp == ';' && !have) {
            pp++;
            while (pp < se && (*pp == ' ' || *pp == '\t' || *pp == '\r' || *pp == '\n')) pp++;
            const char *nm = pp;
            while (pp < se && *pp != ';' && *pp != '=') pp++;
            size_t nl = (size_t)(pp - nm);
            if (pp >= se || *pp == ';') continue;
            pp++;
            char val[64];
            size_t vl = 0;
            bool quoted = false;
            if (pp < se && *pp == '"') {
                quoted = true;
                pp++;
                while (pp < se && *pp != '"') { if (*pp == '\\' && pp + 1 < se) pp++; if (vl + 1 < sizeof val) val[vl++] = *pp; pp++; }
                while (pp < se && *pp != ';') pp++;
            } else {
                const char *vs = pp;
                while (pp < se && *pp != ';') pp++;
                const char *vend = pp;
                while (vend > vs && (vend[-1] == ' ' || vend[-1] == '\t')) vend--;
                for (const char *c = vs; c < vend && vl + 1 < sizeof val; c++) val[vl++] = *c;
            }
            val[vl] = 0;
            /* (the first charset with a value of quoted-string code points, whatever it is: mimesniff's "parse a MIME
             * type"; one that names no encoding then gives none) */
            if (nl == 7 && !strncasecmp(nm, "charset", 7) && (vl || quoted)) {
                bool qok = true;
                for (size_t k = 0; k < vl; k++) if (!(val[k] == '\t' || (unsigned char)val[k] >= 0x20) || val[k] == 0x7F) qok = false;
                if (qok) { snprintf(pcs, sizeof pcs, "%s", val); have = true; }
            }
        }
        if (strcmp(ess, essence)) charset[0] = 0;
        if (have) snprintf(charset, sizeof charset, "%s", pcs);
        snprintf(essence, sizeof essence, "%s", ess);
    }
    free(all);
    snprintf(out, cap, "%s", essence);
    if (cs && cscap) snprintf(cs, cscap, "%s", charset);
}
static void response_mime(const char *headers, char *out, size_t cap) { response_mime_cs(headers, out, cap, NULL, 0); }
void frame_response_mime_cs(const char *headers, char *out, size_t cap, char *cs, size_t cscap) { response_mime_cs(headers, out, cap, cs, cscap); }

/* Is it an XML MIME type (text/xml, application/xml, ...+xml)? */
static bool xml_mime(const char *m) {
    size_t n = strlen(m);
    return !strcmp(m, "text/xml") || !strcmp(m, "application/xml") || (n > 4 && !strcmp(m + n - 4, "+xml"));
}

/* (the %XX of a javascript: URL's script) */
static char *wurl_percent_decode(const char *s) {
    size_t n = strlen(s), k = 0;
    char *out = malloc(n + 1);
    if (!out) return NULL;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '%' && i + 2 < n && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
            char hex[3] = { s[i + 1], s[i + 2], 0 };
            out[k++] = (char)strtol(hex, NULL, 16);
            i += 2;
        } else {
            out[k++] = s[i];
        }
    }
    out[k] = 0;
    return out;
}

/* Navigate f to f->url: a new realm and document with the page loaded. */
/* A popup's window of its first about:blank, which script has kept from
 * window.open: HTML has it stay the window through
 * the first navigation.  Here the document gets a realm of its own, so the old
 * window passes on what is asked of it and hears the load. */
static const char k_window_moved[] =
    "(function (id) {"
    /* (what the engine runs its events by stays: the rest is its frame's window, as it is now) */
    /* (nor the language's own globals: this realm's code still running, its postMessage, uses them, and a
     * cross-origin window would not give them) */
    "  var own = /^(__cyber|addEventListener$|removeEventListener$|dispatchEvent$|onload$|(Object|Function|Array|Number|Boolean|String|Symbol|BigInt|Date|Promise|RegExp|Proxy|Reflect|JSON|Math|Intl|Atomics|Iterator|globalThis|undefined|NaN|Infinity|eval|isNaN|isFinite|parseInt|parseFloat|escape|unescape|decodeURI|decodeURIComponent|encodeURI|encodeURIComponent|Map|Set|WeakMap|WeakSet|WeakRef|FinalizationRegistry|ArrayBuffer|SharedArrayBuffer|DataView|[A-Za-z0-9]*Array|[A-Za-z]*Error)$)/, me = window, cur = __cyberWindowById;"
    "  Reflect.ownKeys(me).forEach(function (n) {"
    "    if (typeof n !== 'string' || own.test(n)) return;"
    "    try {"
    "      Object.defineProperty(me, n, { configurable: true,"
    "        get: function () { var to = cur(id); if (!to) return n === 'closed' ? true : /^(close|focus|blur|postMessage)$/.test(n) ? function () {} : undefined; var v = to[n]; return typeof v === 'function' && !/^[A-Z]/.test(n) ? v.bind(to) : v; },"
    "        set: function (v) { var to = cur(id); if (to) to[n] = v; } });"
    "    } catch (e) { /* (one it can't redefine) */ }"
    "  });"
    /* (and what is added there from now on) */
    "  try {"
    "    Object.setPrototypeOf(me, new Proxy({}, {"
    "      get: function (t, p) { var to = cur(id); if (!to) return undefined; var v = to[p]; return typeof v === 'function' ? v.bind(to) : v; },"
    "      has: function (t, p) { var to = cur(id); return !!to && p in to; },"
    "      set: function (t, p, v) { var to = cur(id); if (to) to[p] = v; return true; } }));"
    "  } catch (e) { /* (its prototype is fixed) */ }"
    "})";

bool g_frame_blank_sync;    /* frame_load: an inserted iframe's initial about:blank: its load event at once (HTML 4.8.5 "process the iframe attributes") */
static bool g_frame_initial_only;   /* frame_load: the initial about:blank, no navigation's load */

/* pagehide and pageshow, with whether the page is kept. */
static void frame_fire_transition(JSContextHandle ctx, const char *type, bool persisted) {
    char js[160];
    snprintf(js, sizeof js, "dispatchEvent(new PageTransitionEvent('%s', { persisted: %s }));", type, persisted ? "true" : "false");
    GCValue r = JS_Eval(ctx, js, strlen(js), "<page_transition>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(r)) JS_GetException(ctx);
}

/* (a frame's document and its frames' documents unloaded, theirs after its own: pagehide and unload, once) */
static void frame_unload_tree(Frame *f) {
    if (!SAFE_VALID(f->ctx) || f->unloaded) return;
    f->unloaded = true;
    frame_fire_transition(f->ctx, "pagehide", false);
    if (!SAFE_VALID(f->ctx)) return;
    frame_fire(f->ctx, JS_GetGlobalObject(f->ctx), "unload");
    for (Frame *c = g_frames; c; c = c->next)
        if (c != f && SAFE_VALID(f->ctx) && c->parent == f->ctx && c->state == FRAME_LOADED) frame_unload_tree(c);
}

static void frame_freeze_children(JSContextHandle ctx, bool frozen) {
    timer_freeze_realm(ctx, frozen);
    for (Frame *c = g_frames; c; c = c->next)
        if (c->parent == ctx && SAFE_VALID(c->ctx)) frame_freeze_children(c->ctx, frozen);
}

static bool parent_scripts_pending(const Frame *f);
/* An iframe's document fetched on a thread of its own, so a slow one (an ad's cookie sync, say) holds up neither the
 * parent's parsing nor its DOMContentLoaded; frame_load takes the response when it is in.  The parent's load event
 * waits for them (page_engine.c).  CYBER_SYNC_FRAMES=1: fetched in frame_load, on the main thread, as before. */
typedef struct FrameFetch {
    pthread_mutex_t mu;
    bool done, abandoned;
    char url[8192];
    int mode;
    char initiator[512];
    const char *dest;
    HttpBuffer buf;
    bool ok;
    char err[256];
    char final_url[8192];
} FrameFetch;
static int g_frame_fetches;     /* (started, not yet taken or abandoned) */
int frame_api_fetches_pending(void) { return g_frame_fetches; }
static void frame_fetch_free(FrameFetch *j) {
    http_free_buffer(&j->buf);
    pthread_mutex_destroy(&j->mu);
    free(j);
}
static void *frame_fetch_thread(void *arg) {
    FrameFetch *j = (FrameFetch *)arg;
    http_request_context_set(j->mode, j->initiator);
    extern void http_next_destination(const char *d);
    http_next_destination(j->dest);
    HttpBuffer b = {0};
    char err[256] = {0};
    extern double page_load_trace_clock(void);
    double t0_ = page_load_trace_clock();
    bool ok = http_get_to_memory(j->url, &b, err, sizeof err);
    if (t0_ > 0.0) fprintf(stderr, "[load-trace] %.1f frame fetch: %.1f ms (%.90s)\n", t0_, page_load_trace_clock() - t0_, j->url);
    pthread_mutex_lock(&j->mu);
    bool gone = j->abandoned;
    j->buf = b;
    j->ok = ok;
    snprintf(j->err, sizeof j->err, "%s", err);
    snprintf(j->final_url, sizeof j->final_url, "%s", http_last_url());
    j->done = true;
    pthread_mutex_unlock(&j->mu);
    if (gone) frame_fetch_free(j);
    return NULL;
}
static void frame_fetch_drop(Frame *f) {
    FrameFetch *j = f->nf;
    if (!j) return;
    f->nf = NULL;
    g_frame_fetches--;
    pthread_mutex_lock(&j->mu);
    bool done = j->done;
    j->abandoned = true;
    pthread_mutex_unlock(&j->mu);
    if (done) frame_fetch_free(j);
}
static bool frame_fetch_done(Frame *f) {
    pthread_mutex_lock(&f->nf->mu);
    bool d = f->nf->done;
    pthread_mutex_unlock(&f->nf->mu);
    return d;
}
/* (an iframe's plain https navigation: started now, off the main thread; false when it is frame_load's to fetch) */
static bool frame_fetch_start(Frame *f) {
    static int sync = -1;
    if (sync < 0) sync = cyber_getenv("CYBER_SYNC_FRAMES") ? 1 : 0;
    if (sync || f->nf || f->popup || f->post_body || f->traverse || f->sw_state != 0 || strncmp(f->url, "https://", 8)) return false;
    if (!dom_valid(f->iframe) || !SAFE_VALID(f->parent)) return false;
    const char *ln_ = dom_local_name(f->iframe);
    if (!ln_ || strcmp(ln_, "iframe")) return false;
    if (dom_get_attr_str(f->iframe, "csp")) return false;
    { Frame *pf = frame_of_realm(f->parent); if (pf && pf->req_csp[0]) return false; }
    FrameFetch *j = (FrameFetch *)calloc(1, sizeof *j);
    if (!j) return false;
    pthread_mutex_init(&j->mu, NULL);
    snprintf(j->url, sizeof j->url, "%s", f->url);
    j->mode = HTTP_MODE_FRAME;
    char *po = realm_origin(f->parent);
    snprintf(j->initiator, sizeof j->initiator, "%s", f->init_origin[0] ? f->init_origin : po ? po : "");
    free(po);
    j->dest = "iframe";
    /* (its Referer: the initiating document's URL by the navigation's policy, as frame_load notes it) */
    if (f->referrer[0] && strlen(f->referrer) < 2000) {
        const char *pl = f->initpol[0] ? f->initpol : dom_get_attr_str(f->iframe, "referrerpolicy");
        char note[2400];
        snprintf(note, sizeof note, "|%s|%s", pl && pl[0] ? pl : "-", f->referrer);
        http_note_url_destination(j->url, note);
    }
    pthread_t th;
    if (pthread_create(&th, NULL, frame_fetch_thread, j) != 0) { frame_fetch_free(j); return false; }
    pthread_detach(th);
    f->nf = j;
    g_frame_fetches++;
    return true;
}

/* (could the document have asked for an image: an element that loads one, a style
 * sheet (CSS images), an inline style with url(), a shadow tree; a big one, assumed so.
 * The image cache is the whole tab's, so a frame with none (YouTube's, inserted while
 * the page loads) needn't wait on the page's own images, ~70 ms of its main thread) */
static bool frame_doc_may_have_images(NodeId doc) {
    static const char *const kinds[] = { "img", "image", "picture", "input", "video", "object", "embed",
                                         "style", "link", "template", "feimage", NULL };
    NodeId stack[64];
    int sp = 0, seen = 0;
    for (NodeId n = dom_first_child(doc); n; ) {
        if (++seen > 4000) return true;
        if (dom_kind(n) == DOM_K_ELEMENT) {
            if (dom_shadow_root(n)) return true;
            const char *ln = dom_local_name(n);
            for (int i = 0; ln && kinds[i]; i++)
                if (!strcmp(ln, kinds[i])) return true;
            if (dom_get_attr_str(n, "background")) return true;     /* (body, table, td: a background image) */
            const char *st = dom_get_attr_str(n, "style");
            if (st && strstr(st, "url(")) return true;
            NodeId c = dom_first_child(n);
            if (c) {
                if (sp == 64) return true;
                stack[sp++] = n;
                n = c;
                continue;
            }
        }
        while (n && !dom_next_sibling(n)) n = sp ? stack[--sp] : DOM_NULL;
        if (n) n = dom_next_sibling(n);
    }
    return false;
}

static void frame_load(Frame *f) {
    JSContextHandle first_ctx = GC_HANDLE_NULL;
    GCValue first_win = JS_UNDEFINED;
    char url[8192];
    snprintf(url, sizeof(url), "%s", f->url);
    int traverse = f->traverse;
    f->traverse = 0;
    bool reload = false, replace_entry = false, keep = false;
    /* (the document going: its window hears) */
    if (SAFE_VALID(f->ctx) && !f->dead) {
        GCValue was = JS_GetGlobalObject(f->ctx);
        /* (pageswap: whether a view transition goes on, same-origin only) */
        char *from = realm_url(f->ctx);
        bool same = same_origin(from, url);
        if (!strncmp(from, "about:blank", 11) && strncmp(url, "about:blank", 11) &&
            (f->popup || !strncmp(url, "about:", 6) || same)) {
            first_ctx = f->ctx;
            first_win = was;
            gc_add_root((GCHandle)first_ctx);
            root_value(first_win, true);
            if (f->popup && !f->alias_ctx) { f->alias_ctx = first_ctx; f->alias_win = first_win; }
        }
        free(from);
        char *from_now = realm_url(f->ctx);
        reload = !traverse && !strcmp(from_now, url);
        replace_entry = reload || !strncmp(from_now, "about:blank", 11);
        /* (a popup's page, with a document to come back to, stays: top-level
         * pages are the ones the back/forward cache is for) */
        /* (and none with an opener: a page another can script is not cached) */
        keep = f->popup && f->noopener && !reload && !first_ctx && f->hist && strncmp(from_now, "about:", 6);
        free(from_now);
        GCValue swap = JS_GetPropertyStr(f->ctx, was, "__cyberPageSwap");
        GCValue to = JS_NewString(f->ctx, url), sr = JS_FALSE;
        GCValue sa[3] = { to, JS_NewBool(f->ctx, same), JS_NewString(f->ctx, traverse ? "traverse" : reload ? "reload" : "push") };
        if (JS_IsFunction(f->ctx, swap)) sr = JS_Call(f->ctx, swap, JS_UNDEFINED, 3, sa);
        if (JS_IsException(sr)) { JS_GetException(f->ctx); sr = JS_FALSE; }
        f->view_transition = same && JS_ToBool(f->ctx, sr) > 0;
        free(f->vt_carry);
        f->vt_carry = NULL;
        if (f->view_transition && JS_IsString(sr)) {
            const char *cs = JS_ToCString(f->ctx, sr);
            if (cs) f->vt_carry = strdup(cs);
        }
        frame_fire(f->ctx, was, "beforeunload");
        frame_fire_transition(f->ctx, "pagehide", keep);
        if (!keep) frame_fire(f->ctx, was, "unload");
    }
    if (keep && SAFE_VALID(f->ctx) && f->hist_i < f->hist_n) {
        /* Into the cache: as it is, its timers waiting. */
        FrameDoc *d = &f->hist[f->hist_i];
        d->ctx = f->ctx;
        d->doc = f->doc;
        /* (the transition it started for this doesn't go in with it) */
        static const char skip_js[] = "if (window.__cyberOutboundVT) { __cyberOutboundVT.skipTransition(); window.__cyberOutboundVT = null; }";
        GCValue sk = JS_Eval(f->ctx, skip_js, sizeof skip_js - 1, "<outbound_vt>", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(sk)) JS_GetException(f->ctx);
        timer_microtask_checkpoint(f->ctx);
        frame_freeze_children(f->ctx, true);
        f->ctx = GC_HANDLE_NULL;
        f->doc = DOM_NULL;
    } else {
        frame_discard_realm(f);
    }
    f->state = FRAME_LOADED;
    /* Through the history: from the cache if it is there. */
    if (traverse && f->hist && f->hist_i + traverse >= 0 && f->hist_i + traverse < f->hist_n) {
        f->hist_i += traverse;
        FrameDoc *d = &f->hist[f->hist_i];
        if (SAFE_VALID(d->ctx)) {
            f->ctx = d->ctx;
            f->doc = d->doc;
            d->ctx = GC_HANDLE_NULL;
            snprintf(f->url, sizeof f->url, "%s", d->url);
            frame_freeze_children(f->ctx, false);
            frame_fire_transition(f->ctx, "pageshow", true);
            timer_anim_wake(f->ctx);
            return;
        }
    }
    /* (what its base URL falls back on, as it is now) */
    if (!strncmp(url, "about:", 6)) {
        GCValue pd = JS_GetPropertyStr(f->parent, JS_GetGlobalObject(f->parent), "document");
        GCValue pb = JS_IsObject(pd) ? JS_GetPropertyStr(f->parent, pd, "baseURI") : JS_UNDEFINED;
        const char *pbs = JS_IsString(pb) ? JS_ToCString(f->parent, pb) : NULL;
        snprintf(f->fallback_base, sizeof(f->fallback_base), "%s", pbs ? pbs : "");
        if (pbs) JS_FreeCString(f->parent, pbs);
    }
    /* A frame document, asked for by the parent's origin (which the network
     * process lets through ORB: section 9). */
    char *parent_origin = realm_origin(f->parent);
    HttpRequestContext was;
    http_request_context_get(&was);
    http_request_context_set(HTTP_MODE_FRAME, f->init_origin[0] ? f->init_origin : parent_origin);
    free(parent_origin);
    HttpBuffer buf = {0};
    char err[256] = {0};
    bool blank = !strncmp(url, "about:", 6) || !strncasecmp(url, "javascript:", 11);         /* an empty document, from nowhere */
    /* (a data: URL: its body, its MIME type in its header) */
    bool data = !strncasecmp(url, "data:", 5);
    /* (a popup's top-level navigation to a data: document: blocked, as browsers do, and the popup closed) */
    if (data && f->popup && strncasecmp(url + 5, "image/", 6)) {
        http_request_context_set(was.mode, was.initiator);
        f->closing = true;
        f->state = FRAME_LOADED;
        if (SAFE_VALID(f->ctx)) JS_DefinePropertyValueStr(f->ctx, JS_GetGlobalObject(f->ctx), "closed", JS_TRUE, JS_PROP_CONFIGURABLE);
        return;
    }
    char data_mime[128] = "text/plain";
    bool fetched = false, sw_answered = false;
    if (data) {
        size_t n = 0;
        uint8_t *d = data_url_decode(url, &n);
        if (d) {
            buf.data = (char *)d;
            buf.size = n;
            fetched = true;
        }
        size_t k = 0;
        for (const char *p = url + 5; *p && *p != ';' && *p != ',' && k + 1 < sizeof data_mime; p++)
            data_mime[k++] = (char)(*p >= 'A' && *p <= 'Z' ? *p + 32 : *p);
        if (k) data_mime[k] = 0;
    } else if (!strncmp(url, "blob:", 5)) {
        /* (a blob: URL: the Blob's bytes, its type from the parent's registry) */
        extern bool image_cache_blob_bytes(const char *url, uint8_t **out, size_t *n);
        uint8_t *d = NULL;
        size_t n = 0;
        if (image_cache_blob_bytes(url, &d, &n)) {
            buf.data = (char *)d;
            buf.size = n;
            fetched = true;
            data = true;
            snprintf(data_mime, sizeof data_mime, "text/html");
            if (SAFE_VALID(f->parent)) {
                GCValue reg = JS_GetPropertyStr(f->parent, JS_GetGlobalObject(f->parent), "__blobRegistry");
                GCValue bo = JS_IsObject(reg) ? JS_GetPropertyStr(f->parent, reg, url) : JS_UNDEFINED;
                GCValue ty = JS_IsObject(bo) ? JS_GetPropertyStr(f->parent, bo, "type") : JS_UNDEFINED;
                const char *ts = JS_IsString(ty) ? JS_ToCString(f->parent, ty) : NULL;
                if (ts && ts[0]) {
                    size_t k = 0;
                    for (const char *p = ts; *p && *p != ';' && k + 1 < sizeof data_mime; p++) data_mime[k++] = (char)(*p >= 'A' && *p <= 'Z' ? *p + 32 : *p);
                    data_mime[k] = 0;
                }
                if (ts) JS_FreeCString(f->parent, ts);
            }
        }
    } else if (!blank && f->sw_state == 2 && !strcmp(f->sw_url, url)) {
        buf = f->sw_buf;
        memset(&f->sw_buf, 0, sizeof f->sw_buf);
        fetched = true;
        sw_answered = true;
        f->sw_state = 0;
        /* (a POST the service worker answered: its body sent there, not again) */
        free(f->post_body);
        f->post_body = NULL;
        f->post_len = 0;
    } else if (!blank && f->sw_state == 4 && !strcmp(f->sw_url, url)) {
        f->sw_state = 0;
        fetched = false;
    } else if (!blank && f->nf && !strcmp(f->nf->url, url) && frame_fetch_done(f)) {
        /* (fetched on its own thread: that response, its final URL the one redirects reached) */
        FrameFetch *j = f->nf;
        buf = j->buf;
        memset(&j->buf, 0, sizeof j->buf);
        fetched = j->ok;
        snprintf(err, sizeof err, "%s", j->err);
        http_set_last_url(j->final_url);
        frame_fetch_drop(f);
    } else if (!blank && f->popup && prefetched_for(url)) {
        /* (a top-level navigation a speculation rule prefetched: that response, used once) */
        Prefetched *p_ = prefetched_for(url);
        buf = p_->buf;
        memset(&p_->buf, 0, sizeof p_->buf);
        p_->full = false;
        fetched = true;
        sw_answered = true;
        f->sw_state = 0;
        f->prefetched_nav = true;
        if (strcmp(p_->final_url, p_->url)) { snprintf(url, sizeof(url), "%s", p_->final_url); snprintf(f->url, sizeof(f->url), "%s", p_->final_url); }
    } else if (!blank) {
        f->sw_state = 0;
        /* (its Referer: the initiating document's URL by the navigation's policy, http_download's X-Cyber-Fetch) */
        if (f->referrer[0] && strlen(f->referrer) < 2000) {
            const char *pl = f->initpol[0] ? f->initpol : !f->popup && dom_valid(f->iframe) ? dom_get_attr_str(f->iframe, "referrerpolicy") : NULL;
            char note[2400];
            snprintf(note, sizeof note, "|%s|%s", pl && pl[0] ? pl : "-", f->referrer);
            http_note_url_destination(url, note);
        }
        /* (upgrade-insecure-requests in its creator's policy: an http navigation of it made https first) */
        {
            extern bool dom_csp_uir(JSContextHandle ctx);
            extern void dom_uir_upgrade(char *u, size_t cap);
            if (!strncmp(url, "http://", 7) && SAFE_VALID(f->parent) && dom_csp_uir(f->parent)) {
                dom_uir_upgrade(url, sizeof url);
                snprintf(f->url, sizeof f->url, "%s", url);
            }
        }
        /* (its required CSP, if any: Sec-Required-CSP) */
        f->req_csp[0] = 0;
        if (!f->popup && dom_valid(f->iframe)) {
            const char *ca = dom_get_attr_str(f->iframe, "csp");
            Frame *pf = SAFE_VALID(f->parent) ? frame_of_realm(f->parent) : NULL;
            if (cspee_valid(ca)) snprintf(f->req_csp, sizeof f->req_csp, "%s", ca);
            else if (pf && pf->req_csp[0]) snprintf(f->req_csp, sizeof f->req_csp, "%s", pf->req_csp);
        }
        if (f->req_csp[0]) {
            extern void http_next_extra_header(const char *h);
            char hh[1100];
            snprintf(hh, sizeof hh, "Sec-Required-CSP: %s", f->req_csp);
            http_next_extra_header(hh);
        }
        /* (its request's destination, Fetch Metadata: a popup's a document, else its element's) */
        {
            extern void http_next_destination(const char *d);
            const char *ln_ = !f->popup && dom_valid(f->iframe) ? dom_local_name(f->iframe) : NULL;
            http_next_destination(f->popup ? "document" : ln_ && !strcmp(ln_, "frame") ? "frame" : ln_ && !strcmp(ln_, "embed") ? "embed" :
                                  ln_ && !strcmp(ln_, "object") ? "object" : "iframe");
        }
        if (f->post_body) {
            /* (a form's POST: its body sent, the response the frame's document) */
            char ct_[300];
            snprintf(ct_, sizeof ct_, "Content-Type: %s", f->post_type[0] ? f->post_type : "application/x-www-form-urlencoded");
            /* (and its Origin, Fetch "append a request Origin header": a POST's always) */
            char or_[600];
            snprintf(or_, sizeof or_, "Origin: %s", f->post_origin[0] ? f->post_origin : "null");
            const char *hd_[2] = { ct_, or_ };
            int st_ = 0;
            fetched = http_post_to_memory(url, (const char *)f->post_body, f->post_len, hd_, 2, &buf, &st_, err, sizeof(err));
            free(f->post_body);
            f->post_body = NULL;
            f->post_len = 0;
        } else
        fetched = http_get_to_memory(url, &buf, err, sizeof(err));
    }
    http_request_context_set(was.mode, was.initiator);
    /* (a navigation its initiator's Connection-Allowlist forbids, or a redirect of it: an error document; csp.js "cal") */
    bool cal_block = false;
    if (fetched && !data && !sw_answered && SAFE_VALID(f->parent)) {
        extern int dom_csp_check(JSContextHandle ctx, const char *kind, const char *url, GCValue el, int flags);
        const char *fin_ = http_last_url();
        if (!dom_csp_check(f->parent, "cal", url, JS_NULL, 0)) cal_block = true;
        else if (fin_[0] && strcmp(fin_, url) && !dom_csp_check(f->parent, "cal", fin_, JS_NULL, 1)) cal_block = true;
    }
    /* The frame's document is where it ended, after redirects: its origin,
     * location and base URL are that URL's. */
    snprintf(g_frame_req_url, sizeof g_frame_req_url, "%s", url);
    if (fetched && !data && !sw_answered && http_last_url()[0]) {
        /* (a redirect whose Location has no fragment keeps the request's, Fetch "HTTP-redirect fetch" step 11) */
        char frag[1024] = "";
        const char *rh = strchr(url, '#');
        if (rh && !strchr(http_last_url(), '#')) snprintf(frag, sizeof frag, "%s", rh);
        snprintf(url, sizeof(url), "%s%s", http_last_url(), frag);
        snprintf(f->url, sizeof(f->url), "%s", url);
    }
    refpol_of_headers(fetched && !data ? buf.headers : NULL, fetched && !data ? buf.headers_size : 0, f->refpol, sizeof f->refpol);
    csp_of_headers(fetched && !data ? buf.headers : NULL, fetched && !data ? buf.headers_size : 0, false, f->csp[0], sizeof f->csp[0]);
    header_join(fetched && !data ? buf.headers : NULL, fetched && !data ? buf.headers_size : 0, "permissions-policy", f->pp, sizeof f->pp);
    header_join(fetched && !data ? buf.headers : NULL, fetched && !data ? buf.headers_size : 0, "reporting-endpoints", f->re, sizeof f->re);
    header_join(fetched && !data ? buf.headers : NULL, fetched && !data ? buf.headers_size : 0, "server-timing", f->st, sizeof f->st);
    header_join(fetched && !data ? buf.headers : NULL, fetched && !data ? buf.headers_size : 0, "permissions-policy-report-only", f->ppro, sizeof f->ppro);
    header_join(fetched && !data ? buf.headers : NULL, fetched && !data ? buf.headers_size : 0, "connection-allowlist", f->cal, sizeof f->cal);
    if (fetched && !data) {
        /* (the realm made for it sees what its Link header preloads: layout_api.c g_rt_realm_floor) */
        extern long g_rt_realm_floor;
        g_rt_realm_floor = (long)http_resource_log_count();
        frame_link_header_preloads(buf.headers, buf.headers_size, url, f->refpol);
    }
    csp_of_headers(fetched && !data ? buf.headers : NULL, fetched && !data ? buf.headers_size : 0, true, f->csp[1], sizeof f->csp[1]);
    f->coep = coep_of_headers(fetched && !data ? buf.headers : NULL, fetched && !data ? buf.headers_size : 0);
    /* (a response that doesn't agree to its required CSP: blocked, as X-Frame-Options blocks; one that agrees by
     * Allow-CSP-From has the policy as its own too) */
    bool cspee_block = false;
    if (fetched && !data && !f->popup && SAFE_VALID(f->parent) && f->req_csp[0]) {
        char *po = realm_origin(f->parent);
        bool adopt = false;
        if (!cspee_allows(buf.headers, buf.headers_size, f->req_csp, po, &adopt)) cspee_block = true;
        else if (adopt) {
            size_t cl = strlen(f->csp[0]);
            snprintf(f->csp[0] + cl, sizeof f->csp[0] - cl, "%s%s", cl ? ", " : "", f->req_csp);
        }
        free(po);
    }
    /* (a framed response its X-Frame-Options forbids: an error document of an opaque origin in its place; a network
     * error's frame too, HTML "navigate" with a network error's response: its document no one can reach) */
    bool net_error_ = !fetched && !buf.headers && strncmp(err, "HTTP error", 10) && !blank && !data && !f->popup && SAFE_VALID(f->parent) && !strncmp(url, "http", 4);
    if (net_error_ || (fetched && !data && SAFE_VALID(f->parent) && (cal_block || (!f->popup && (cspee_block || !xfo_allows(buf.headers, buf.headers_size, f->csp[0], url, f->parent)))))) {
        http_free_buffer(&buf);
        memset(&buf, 0, sizeof buf);
        fetched = true;
        data = true;
        snprintf(data_mime, sizeof data_mime, "text/html");
        snprintf(url, sizeof url, "data:text/html,");
        snprintf(f->url, sizeof f->url, "%s", url);
        f->csp[0][0] = f->csp[1][0] = 0;
        f->refpol[0] = 0;
        f->coep = false;
    }
    /* (a popup's document whose COOP its opener's doesn't allow: a new browsing context group, severed) */
    if (f->popup) {
        char rc[32];
        coop_of_headers(fetched && !data ? buf.headers : NULL, fetched && !data ? buf.headers_size : 0, rc, sizeof rc);
        Frame *of = SAFE_VALID(f->parent) ? frame_of_realm(f->parent) : NULL;
        const char *oc = of ? of->coop : g_page_coop;
        if (!oc[0]) oc = "unsafe-none";
        char *oo = SAFE_VALID(f->parent) ? realm_origin(f->parent) : NULL;
        bool same = oo && same_origin(oo, url);
        free(oo);
        bool keep;
        if (!strcmp(oc, "unsafe-none") && !strcmp(rc, "unsafe-none")) keep = true;
        else if ((!strcmp(oc, "same-origin-allow-popups") || !strcmp(oc, "noopener-allow-popups")) && !strcmp(rc, "unsafe-none")) keep = true;
        else if (!strcmp(oc, rc) && same && strcmp(rc, "noopener-allow-popups")) keep = true;
        else keep = false;
        if (!keep && !blank) f->coop_severed = true;
        snprintf(f->coop, sizeof f->coop, "%s", rc);
    }
    /* (the browsing context's name: its, not the document's; kept as the next document comes) */
    char keep_name[256] = "";
    if (SAFE_VALID(f->ctx)) {
        GCValue nm = JS_GetPropertyStr(f->ctx, JS_GetGlobalObject(f->ctx), "name");
        const char *ns = JS_IsString(nm) ? JS_ToCString(f->ctx, nm) : NULL;
        if (ns) snprintf(keep_name, sizeof keep_name, "%s", ns);
    }
    if (!keep_name[0] && f->wname[0]) snprintf(keep_name, sizeof keep_name, "%s", f->wname);
    f->wname[0] = 0;
    /* (none yet: its container's name attribute, an iframe's, frame's or object's, HTML 7.3.6) */
    if (!keep_name[0] && !f->popup && dom_valid(f->iframe)) {
        const char *en = dom_get_attr_str(f->iframe, "name");
        if (en && en[0]) snprintf(keep_name, sizeof keep_name, "%s", en);
    }
    /* (a javascript: URL: its script's result is the new document, at the URL of the one it replaces) */
    char *jsrc = NULL;
    if (!strncasecmp(url, "javascript:", 11)) {
        jsrc = strdup(url);
        char *prev = SAFE_VALID(f->ctx) ? realm_url(f->ctx) : NULL;
        snprintf(url, sizeof url, "%s", prev && prev[0] && strncasecmp(prev, "javascript:", 11) ? prev : "about:blank");
        snprintf(f->url, sizeof f->url, "%s", url);
        free(prev);
    }
    if (!frame_new_realm(f)) {
        free(jsrc);
        http_free_buffer(&buf);
        return;
    }
    if (!traverse) {
        /* (a reload: the same entry, its id too) */
        char kid[48] = "";
        if (reload && replace_entry && f->hist && f->hist_i < f->hist_n) snprintf(kid, sizeof kid, "%s", f->hist[f->hist_i].id);
        frame_history_commit(f, url, replace_entry);
        if (kid[0] && f->hist) snprintf(f->hist[f->hist_i].id, sizeof f->hist[f->hist_i].id, "%s", kid);
    }
    frame_setup_window(f);
    /* (the first window, the one its opener holds: the new one's from now, before its scripts run (they may post to the
     * opener, which answers at once)) */
    if (first_ctx) {
        GCValue moved = JS_Eval(first_ctx, k_window_moved, sizeof k_window_moved - 1, "<window_moved>", JS_EVAL_TYPE_GLOBAL);
        GCValue now = JS_NewInt32(first_ctx, (int32_t)f->id);
        if (JS_IsFunction(first_ctx, moved) && JS_IsException(JS_Call(first_ctx, moved, JS_UNDEFINED, 1, &now))) JS_GetException(first_ctx);
        else if (JS_IsException(moved)) JS_GetException(first_ctx);
    }
    frame_set_document_referrer(f);
    if (keep_name[0] && SAFE_VALID(f->ctx))
        JS_SetPropertyStr(f->ctx, JS_GetGlobalObject(f->ctx), "name", JS_NewString(f->ctx, keep_name));
    if (f->coop_severed && SAFE_VALID(f->ctx)) {
        static const char sev_js[] = "Object.defineProperty(window, 'opener', { value: null, writable: true, configurable: true, enumerable: true });";
        GCValue r = JS_Eval(f->ctx, sev_js, sizeof sev_js - 1, "<coop>", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(r)) JS_GetException(f->ctx);
    }
    frame_index_define(f->parent);
    JSContextHandle ctx = f->ctx;
    char mime[128];
    response_mime(fetched ? buf.headers : NULL, mime, sizeof mime);
    if (data) snprintf(mime, sizeof mime, "%s", data_mime);
    if ((fetched || data) && mime[0]) {
        GCValue fd = dom_js(ctx, f->doc);
        if (JS_IsObject(fd)) JS_DefinePropertyValueStr(ctx, fd, "__cyber_ct", JS_NewString(ctx, mime), JS_PROP_CONFIGURABLE);
    }
    /* (a Refresh header: the document's declarative refresh, as a <meta http-equiv=refresh>'s, platform_api.js) */
    for (size_t i = 0; fetched && buf.headers && i + 8 <= buf.headers_size; i++) {
        if ((i && buf.headers[i - 1] != '\n') || strncasecmp(buf.headers + i, "refresh:", 8)) continue;
        const char *p = buf.headers + i + 8, *e = buf.headers + buf.headers_size;
        while (p < e && (*p == ' ' || *p == '\t')) p++;
        const char *le = p;
        while (le < e && *le != '\r' && *le != '\n') le++;
        while (le > p && (le[-1] == ' ' || le[-1] == '\t')) le--;
        GCValue fd = dom_js(ctx, f->doc);
        if (JS_IsObject(fd)) JS_DefinePropertyValueStr(ctx, fd, "__cyber_refresh", JS_NewStringLen(ctx, p, (size_t)(le - p)), JS_PROP_CONFIGURABLE);
        break;
    }
    HtmlPageStream *ps = html_page_stream_begin_frame(ctx, url);
    if (ps && fetched && xml_mime(mime)) html_page_stream_set_xml(ps, mime);
    else if (ps && fetched && buf.data && strncasecmp(mime, "image/", 6)) {
        /* (an HTML or text page's bytes: their encoding sniffed, the transport's charset first, else a same-origin
         * parent's document's, HTML 13.2.3.2's "the encoding of the parent") */
        char cs[64] = "", mm_[128];
        response_mime_cs(buf.headers, mm_, sizeof mm_, cs, sizeof cs);
        char inh[32] = "";
        if (SAFE_VALID(f->parent) && !f->popup) {
            char *po = realm_url(f->parent);
            if (po && same_origin(po, url)) {
                GCValue pd = JS_GetPropertyStr(f->parent, JS_GetGlobalObject(f->parent), "document");
                GCValue pcs = JS_IsObject(pd) ? JS_GetPropertyStr(f->parent, pd, "characterSet") : JS_UNDEFINED;
                const char *pc = JS_IsString(pcs) ? JS_ToCString(f->parent, pcs) : NULL;
                if (pc) snprintf(inh, sizeof inh, "%s", pc);
            }
            free(po);
        }
        /* (a JSON document: UTF-8, whatever its parent's encoding, the JSON MIME types' own) */
        {
            size_t ml = strlen(mm_);
            if (!cs[0] && (!strcasecmp(mm_, "application/json") || !strcasecmp(mm_, "text/json") || (ml > 5 && !strcasecmp(mm_ + ml - 5, "+json"))))
                snprintf(cs, sizeof cs, "%s", "utf-8");
        }
        html_page_stream_set_bytes(ps, cs, inh);
    }
    /* (a sandboxed frame without allow-scripts: scripting off, its noscript parsed as markup) */
    extern bool g_dom_parse_noscript_plain;
    bool held_ns_ = g_dom_parse_noscript_plain;
    {
        const char *sb_ = f->iframe ? dom_get_attr_str(f->iframe, "sandbox") : NULL;
        bool scripts_ = false;
        for (const char *q_ = sb_; q_ && *q_ && !scripts_; ) {
            while (*q_ == ' ' || *q_ == '\t' || *q_ == '\n' || *q_ == '\r' || *q_ == '\f') q_++;
            const char *e_ = q_;
            while (*e_ && *e_ != ' ' && *e_ != '\t' && *e_ != '\n' && *e_ != '\r' && *e_ != '\f') e_++;
            if (e_ - q_ == 13 && !strncasecmp(q_, "allow-scripts", 13)) scripts_ = true;
            q_ = e_;
        }
        g_dom_parse_noscript_plain = sb_ && !scripts_;
    }
    if (ps) {
        /* (about:srcdoc: the attribute's markup) */
        const char *srcdoc = !strcmp(url, "about:srcdoc") ? dom_get_attr_str(f->iframe, "srcdoc") : NULL;
        const char *js_out = NULL;
        size_t js_out_n = 0;
        if (jsrc) {
            /* (a javascript: URL: what its script returns, as a string, is the document) */
            char *body = wurl_percent_decode(jsrc + 11);
            GCValue v = JS_Eval(ctx, body ? body : "", body ? strlen(body) : 0, "<javascript-url>", JS_EVAL_TYPE_GLOBAL);
            free(body);
            if (JS_IsException(v)) JS_GetException(ctx);
            else if (JS_IsString(v)) js_out = JS_ToCStringLen(ctx, &js_out_n, v);
        }
        if (js_out) html_page_stream_feed(ps, js_out, js_out_n);
        else if (jsrc) { /* (nothing to show) */ }
        else if (srcdoc && srcdoc[0]) html_page_stream_feed(ps, srcdoc, strlen(srcdoc));
        else if (fetched && !strncasecmp(mime, "image/", 6) && strcasecmp(mime, "image/svg+xml")) {
            /* (an image document) */
            char hb[2300];
            int hn = snprintf(hb, sizeof hb, "<!doctype html><html><head><style>html,body{margin:0}img{display:block}</style></head><body><img src=\"%s\"></body></html>", url);
            if (hn > 0 && hn < (int)sizeof hb) html_page_stream_feed(ps, hb, (size_t)hn);
        }
        else if (fetched && buf.data && buf.size && !strncasecmp(mime, "text/plain", 10)) {
            /* (a text document: its text in a pre) */
            static const char *const pre = "<!doctype html><html><body><pre>";
            html_page_stream_feed(ps, pre, strlen(pre));
            for (size_t i = 0; i < buf.size; i++) {
                char c = buf.data[i];
                if (c == '<') html_page_stream_feed(ps, "&lt;", 4);
                else if (c == '&') html_page_stream_feed(ps, "&amp;", 5);
                else html_page_stream_feed(ps, &c, 1);
            }
        }
        else if (fetched && !strncasecmp(mime, "application/pdf", 15)) {
            /* (a PDF: the viewer's page, its gray around the document; none in a sandboxed frame, where plugins are blocked) */
            bool sbx_ = f->iframe && dom_get_attr_str(f->iframe, "sandbox") != NULL;
            static const char *const pv = "<!doctype html><html><body style=\"margin:0;background:#525659;height:100vh\"></body></html>";
            if (!sbx_) html_page_stream_feed(ps, pv, strlen(pv));
        }
        else if (fetched && buf.data && buf.size) html_page_stream_feed(ps, buf.data, buf.size);
        else if (!blank) platform_log(LOG_LEVEL_WARN, "frame", "could not fetch frame %s: %s", url, err);
        html_page_stream_finish(ps, NULL);
    }
    g_dom_parse_noscript_plain = held_ns_;
    http_free_buffer(&buf);
    free(jsrc);
    if (!SAFE_VALID(f->ctx)) return;    /* (a script removed the frame) */
    /* (its own frames waiting to load: loaded first, so its load event comes after theirs) */
    for (int guard_ = 0; guard_ < 64 && SAFE_VALID(f->ctx); guard_++) {
        Frame *c = g_frames;
        /* (one whose document comes on a thread of its own: loaded by frame_api_process once it is in) */
        while (c && !(c->parent == f->ctx && c->state == FRAME_PENDING && dom_valid(c->iframe) && dom_is_connected(c->iframe) &&
                      !c->closing && !parent_scripts_pending(c) && !((c->nf || frame_fetch_start(c)) && !frame_fetch_done(c)))) c = c->next;
        if (!c) break;
        frame_load(c);
    }
    if (!SAFE_VALID(f->ctx)) return;
    /* (an about:blank document: its creator's encoding, HTML "create a new browsing context") */
    const char *jsrc_ = !f->popup && dom_valid(f->iframe) ? dom_get_attr_str(f->iframe, "src") : NULL;
    while (jsrc_ && (*jsrc_ == ' ' || *jsrc_ == '\t' || *jsrc_ == '\n')) jsrc_++;
    if (!strncmp(f->url, "about:blank", 11) && SAFE_VALID(f->parent) && !(jsrc_ && !strncasecmp(jsrc_, "javascript:", 11))) {
        GCValue pd = JS_GetPropertyStr(f->parent, JS_GetGlobalObject(f->parent), "document");
        GCValue cs = JS_IsObject(pd) ? JS_GetPropertyStr(f->parent, pd, "characterSet") : JS_UNDEFINED;
        const char *c = JS_IsString(cs) ? JS_ToCString(f->parent, cs) : NULL;
        GCValue cd = JS_GetPropertyStr(f->ctx, JS_GetGlobalObject(f->ctx), "document");
        if (c && strcmp(c, "UTF-8") && JS_IsObject(cd))
            JS_DefinePropertyValueStr(f->ctx, cd, "__cyber_charset", JS_NewString(f->ctx, c), JS_PROP_CONFIGURABLE);
    }
    /* (a prefetched navigation's document: its navigation timing entry says so) */
    if (f->prefetched_nav) {
        f->prefetched_nav = false;
        JS_DefinePropertyValueStr(f->ctx, JS_GetGlobalObject(f->ctx), "__cyberNavPrefetched", JS_TRUE, JS_PROP_CONFIGURABLE);
    }
    /* (its images, CSS ones too, requested by now: they delay its load event, HTML "delay the load event") */
    {
        extern struct ImageCache *display_list_get_image_cache(void);
        extern bool image_cache_wait_pending_ms(struct ImageCache *c, int timeout_ms);
        struct ImageCache *ic_ = display_list_get_image_cache();
        if (ic_ && frame_doc_may_have_images(f->doc)) image_cache_wait_pending_ms(ic_, 2000);
        if (!SAFE_VALID(f->ctx)) return;
    }
    static const char lifecycle_js[] =
        "(window.__cyberDocSet ? __cyberDocSet(document, 'readyState', 'interactive') : (document.readyState = 'interactive'));"
        "__cyberDispatchTrusted(document, new Event('DOMContentLoaded', { bubbles: true }));"
        "(window.__cyberDocSet ? __cyberDocSet(document, 'readyState', 'complete') : (document.readyState = 'complete'));"
        "if (window.__cyberPageReveal) __cyberPageReveal();"
        "window.dispatchEvent(new Event('load'));"
        "window.dispatchEvent(new PageTransitionEvent('pageshow', { persisted: false }));";
    GCValue r = JS_Eval(ctx, lifecycle_js, sizeof(lifecycle_js) - 1, "<frame_lifecycle>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(r)) JS_GetException(ctx);
    if (first_ctx) {
        /* (it hears this one, gone as its realm is) */
        JS_SetProperty(first_ctx, first_win, inactive_atom(first_ctx), JS_FALSE);
        frame_fire(first_ctx, first_win, "load");
        JS_SetProperty(first_ctx, first_win, inactive_atom(first_ctx), JS_TRUE);
        root_value(first_win, false);
        gc_remove_root((GCHandle)first_ctx);
    }
    if (!g_frame_initial_only) {
        /* (its parent still being parsed: the frame's load event when the parse ends, the scripts after it run first) */
        static const char later_js[] =
            "(function (fr) { if (document.readyState !== 'loading') return false;"
            " document.addEventListener('DOMContentLoaded', function () { if (window.__cyberDispatchTrusted) __cyberDispatchTrusted(fr, new Event('load')); else fr.dispatchEvent(new Event('load')); }, { once: true }); return true; })";
        bool queued = false;
        GCValue fn = JS_Eval(f->parent, later_js, sizeof later_js - 1, "<frame_load_later>", JS_EVAL_TYPE_GLOBAL);
        GCValue fr = dom_js(f->parent, f->iframe);
        if (!g_frame_blank_sync && JS_IsFunction(f->parent, fn) && JS_IsObject(fr)) {
            GCValue q = JS_Call(f->parent, fn, JS_UNDEFINED, 1, &fr);
            if (JS_IsException(q)) JS_GetException(f->parent);
            else queued = JS_ToBool(f->parent, q);
        } else if (JS_IsException(fn)) JS_GetException(f->parent);
        if (!queued) frame_fire(f->parent, fr, "load");
    }
}

/* A frame's document written from outside (document.open, write, close): the parser
 * stopped, so its load events come in a task of their own. */
/* __cyberSwNavDone(frameId, status, headers, bytes): a service worker's answer to a frame's navigation (sw.js): status > 0
 * its response (headers "Name: value" lines), 0 the network's, -1 a network error */
static GCValue js_sw_nav_done(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    int32_t id = 0, st = 0;
    if (argc < 2) return JS_UNDEFINED;
    JS_ToInt32(ctx, &id, argv[0]);
    JS_ToInt32(ctx, &st, argv[1]);
    Frame *f = NULL;
    for (Frame *q = g_frames; q && !f; q = q->next) if ((int32_t)q->id == id) f = q;
    if (!f || f->sw_state != 1) return JS_UNDEFINED;
    if (st == 0) { f->sw_state = 3; return JS_UNDEFINED; }
    if (st < 0) { f->sw_state = 4; return JS_UNDEFINED; }
    http_free_buffer(&f->sw_buf);
    memset(&f->sw_buf, 0, sizeof f->sw_buf);
    size_t hl = 0;
    const char *h = argc > 2 && JS_IsString(argv[2]) ? JS_ToCStringLen(ctx, &hl, argv[2]) : NULL;
    if (h) { f->sw_buf.headers = (char *)malloc(hl + 1); memcpy(f->sw_buf.headers, h, hl); f->sw_buf.headers[hl] = 0; f->sw_buf.headers_size = hl; JS_FreeCString(ctx, h); }
    size_t n = 0;
    const uint8_t *b = argc > 3 ? JS_GetArrayBuffer(ctx, &n, argv[3]) : NULL;
    if (!b && argc > 3) { JS_GetException(ctx); n = 0; }
    f->sw_buf.data = (char *)malloc(n + 1);
    if (b && n) memcpy(f->sw_buf.data, b, n);
    f->sw_buf.data[n] = 0;
    f->sw_buf.size = n;
    f->sw_state = 2;
    return JS_UNDEFINED;
}

/* (the realm of the frame whose document doc is, with its URL for a base; NULL a document of no frame's) */
JSContextHandle frame_api_ctx_of_doc(NodeId doc, char *base, size_t cap)
{
    for (Frame *f = g_frames; f; f = f->next) {
        if (!SAFE_VALID(f->ctx) || !SAFE_VALID(f->parent) || f->dead || f->closing) continue;
        GCValue dv = JS_GetPropertyStr(f->ctx, JS_GetGlobalObject(f->ctx), "document");
        if (dom_node_of(dv) != doc) continue;
        GCValue bu = JS_GetPropertyStr(f->ctx, dv, "baseURI");
        const char *b = JS_IsString(bu) ? JS_ToCString(f->ctx, bu) : NULL;
        snprintf(base, cap, "%s", b ? b : f->url);
        if (b) JS_FreeCString(f->ctx, b);
        return f->ctx;
    }
    return NULL;
}

void frame_api_doc_closed(JSContextHandle ctx, NodeId doc)
{
    (void)ctx;
    for (Frame *f = g_frames; f; f = f->next) {
        if (!SAFE_VALID(f->ctx) || !SAFE_VALID(f->parent)) continue;
        GCValue dv = JS_GetPropertyStr(f->ctx, JS_GetGlobalObject(f->ctx), "document");
        if (dom_node_of(dv) != doc) continue;
        static const char src[] =
            "(function (win, frame) { setTimeout(function () {"
            " try { if (win.__cyberDocSet) win.__cyberDocSet(win.document, 'readyState', 'complete'); else win.document.readyState = 'complete'; } catch (e) {}"
            " win.dispatchEvent(new win.Event('load'));"
            " if (frame) { if (window.__cyberDispatchTrusted) __cyberDispatchTrusted(frame, new Event('load')); else frame.dispatchEvent(new Event('load')); }"
            "}, 0); })";
        GCValue fn = JS_Eval(f->parent, src, sizeof src - 1, "<frame_doc_closed>", JS_EVAL_TYPE_GLOBAL);
        GCValue argv[2] = { JS_GetGlobalObject(f->ctx), dom_js(f->parent, f->iframe) };
        if (!JS_IsFunction(f->parent, fn) || JS_IsException(JS_Call(f->parent, fn, JS_UNDEFINED, 2, argv))) JS_GetException(f->parent);
        return;
    }
}

/* ---- window[i], window.length (HTML 7.2.3: the document-tree child
 * navigables), from the iframes of the realm's document in tree order ---- */

/* The frame of the i-th iframe with a browsing context in ctx's document
 * (or the count of them, with i < 0). */
static void frame_ensure(Frame *f);

static Frame *child_frame(JSContextHandle ctx, int i, int *count) {
    NodeId doc = dom_node_of(JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "document"));
    int k = 0;
    if (dom_valid(doc)) {
        uint32_t r = dom_slot(doc);
        for (uint32_t s = r; s; s = dom_next_in_subtree(s, r)) {
            if (g_dom.kind[s] != DOM_K_ELEMENT) continue;
            Frame *f = frame_of_iframe(dom_id_of(s));
            if (f && f->parent == ctx) frame_ensure(f);
            if (!f || f->parent != ctx || !SAFE_VALID(f->ctx)) continue;
            if (k++ == i) return f;
        }
    }
    if (count) *count = k;
    return NULL;
}

static GCValue js_window_index_get(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv, int magic) {
    (void)this_val; (void)argc; (void)argv;
    Frame *f = child_frame(ctx, magic, NULL);
    return f ? window_seen_from(ctx, f->id) : JS_UNDEFINED;
}

static GCValue js_window_length_get(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    int n = 0;
    child_frame(ctx, -1, &n);
    return JS_NewInt32(ctx, n);
}

/* Index properties 0 .. count - 1 on ctx's window (each read live), and
 * its length; defined as frames come (never taken back: one past the count
 * reads undefined). */
static void frame_index_define(JSContextHandle ctx) {
    if (!SAFE_VALID(ctx)) return;
    GCValue g = JS_GetGlobalObject(ctx);
    int n = 0;
    child_frame(ctx, -1, &n);
    int32_t have = 0;
    GCValue hv = JS_GetPropertyStr(ctx, g, "__cyber_frame_indices");
    if (JS_IsNumber(hv)) JS_ToInt32(ctx, &have, hv);
    else {
        JSAtom la = JS_NewAtom(ctx, "length");
        JS_DefinePropertyGetSet(ctx, g, la, JS_NewCFunction(ctx, js_window_length_get, "length", 0), JS_UNDEFINED,
                                JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
        JS_FreeAtom(ctx, la);
    }
    for (int i = have; i < n; i++) {
        JSAtom a = JS_NewAtomUInt32(ctx, (uint32_t)i);
        JS_DefinePropertyGetSet(ctx, g, a, JS_NewCFunctionMagic(ctx, js_window_index_get, "", 0, JS_CFUNC_generic_magic, i),
                                JS_UNDEFINED, JS_PROP_CONFIGURABLE);
        JS_FreeAtom(ctx, a);
    }
    /* (a frame gone: its index with it) */
    for (int i = n; i < have; i++) {
        JSAtom a = JS_NewAtomUInt32(ctx, (uint32_t)i);
        JS_DeleteProperty(ctx, g, a, 0);
        JS_FreeAtom(ctx, a);
    }
    if (n != have)
        JS_DefinePropertyValueStr(ctx, g, "__cyber_frame_indices", JS_NewInt32(ctx, n), JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
}

/* Queue a navigation of iframe to url (resolved), run by the event loop. */
static void frame_navigate(JSContextHandle parent, NodeId iframe, const char *url) {
    Frame *f = frame_of_iframe(iframe);
    if (!f) {
        f = (Frame *)calloc(1, sizeof(*f));
        if (!f) return;
        f->iframe = iframe;
        f->id = g_next_id++;
        f->factory = JS_UNDEFINED;
        f->next = g_frames;
        g_frames = f;
    }
    f->parent = parent;
    snprintf(f->url, sizeof(f->url), "%s", url);
    frame_referrer_from(f, parent);
    f->state = FRAME_PENDING;
}

/* Is the frame's parent an XML document still loading?  Its scripts run
 * once it is parsed whole (not as they are met, as an HTML document's do):
 * its frames wait for them, or their load events would come before the
 * handlers those scripts define. */
/* __cyberStopFrames(): window.stop() in this realm: its frames' navigations not begun yet dropped, each keeping
 * the document it has (its initial about:blank, what script put in it) */
static GCValue js_stop_frames(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    for (Frame *f = g_frames; f; f = f->next)
        if (f->parent == ctx && f->state == FRAME_PENDING && f->ctx) f->state = FRAME_LOADED;
    return JS_UNDEFINED;
}

static bool parent_scripts_pending(const Frame *f) {
    if (!SAFE_VALID(f->parent)) return false;
    NodeId doc = dom_owner(f->iframe);
    if (!dom_valid(doc) || !(dom_flags(doc) & DOMF_XML_DOCUMENT)) return false;
    GCValue d = dom_js(f->parent, doc);
    const char *rs = JS_IsObject(d) ? JS_ToCString(f->parent, JS_GetPropertyStr(f->parent, d, "readyState")) : NULL;
    bool loading = rs && !strcmp(rs, "loading");
    if (rs) JS_FreeCString(f->parent, rs);
    return loading;
}

/* (an XML page's nodes going back in, as its parser would have: its iframes
 * out of the tree meanwhile aren't gone) */
static bool g_frames_held;
void frame_api_hold(bool hold) { g_frames_held = hold; }

/* The frame's content box and whether it's rendered, as a layout has found them. */
void frame_api_note_box(NodeId iframe, double w, double h, double zoom)
{
    Frame *f = frame_of_iframe(iframe);
    if (f) { f->box_w = w; f->box_h = h; f->hidden = false; if (zoom > 0.0) f->zoom = zoom; }
}
/* (its element's zoom: its document laid out that much smaller, painted that much bigger) */
double frame_api_frame_zoom(NodeId iframe)
{
    Frame *f = frame_of_iframe(iframe);
    return f && f->zoom > 0.0 ? f->zoom : 1.0;
}

/* The frames to paint, deepest first (a parent's list holds its children's): their
 * elements, documents, realms and content boxes. */
int frame_api_paint_list(NodeId *iframes, NodeId *docs, JSContextHandle *ctxs, double *ws, double *hs, int cap)
{
    int n = 0, maxd = 0;
    for (int pass = 16; pass >= 0 && n < cap; pass--) {
        for (Frame *f = g_frames; f && n < cap; f = f->next) {
            if (f->dead || f->popup || f->state != FRAME_LOADED || f->hidden || !SAFE_VALID(f->ctx) || !dom_valid(f->iframe) || !dom_valid(f->doc)) continue;
            int d = 0;
            for (Frame *p = f; p && d < 16; d++) {
                Frame *up = NULL;
                for (Frame *q = g_frames; q; q = q->next) if (q->ctx == p->parent) { up = q; break; }
                p = up;
            }
            if (d - 1 != pass) continue;
            double w = f->box_w, h = f->box_h;
            if (w <= 0.0 || h <= 0.0) continue;
            iframes[n] = f->iframe; docs[n] = f->doc; ctxs[n] = f->ctx; ws[n] = w; hs[n] = h;
            n++;
        }
    }
    (void)maxd;
    return n;
}

/* A frame realm's size as its parent has it now (a class or sheet may have just
 * changed it), before its style is asked after; once per change to the page. */
void frame_api_sync_size(JSContextHandle ctx) {
    extern uint64_t g_dom_layout_requests;
    static uint64_t seen;
    static JSContextHandle seen_ctx;
    if (!g_frames || (seen == g_dom_layout_requests && seen_ctx == ctx)) return;
    for (Frame *f = g_frames; f; f = f->next) {
        if (f->ctx != ctx || f->dead || f->popup || f->state != FRAME_LOADED || !SAFE_VALID(f->parent)) continue;
        seen = g_dom_layout_requests;
        seen_ctx = ctx;
        layout_api_update(f->parent);
        if (!layout_query_valid()) return;
        double w = 0.0, h = 0.0;
        bool hidden = !layout_query_rendered(f->iframe);
        layout_query_content_size(f->iframe, &w, &h);
        double z = layout_query_zoom(f->iframe);
        GCValue fn = JS_GetPropertyStr(f->ctx, JS_GetGlobalObject(f->ctx), "__cyberFrameResized");
        if (!JS_IsFunction(f->ctx, fn)) return;
        GCValue args[5] = { JS_NewBool(f->ctx, hidden), JS_NewFloat64(f->ctx, w), JS_NewFloat64(f->ctx, h), JS_NewFloat64(f->ctx, z), JS_TRUE };
        if (JS_IsException(JS_Call(f->ctx, fn, JS_UNDEFINED, 5, args))) JS_GetException(f->ctx);
        return;
    }
}

/* The frames whose size changed, when anything in the page changed. */
int frame_api_resize_tick(void) {
    static uint64_t seen, seen_rendered;
    static unsigned long long last;
    extern uint64_t g_dom_layout_requests;
    uint64_t changes = g_dom_layout_requests;
    if (!g_frames || (seen == changes && seen_rendered == changes)) return 0;
    seen = changes;
    /* Whether each frame's element is still rendered, from its parent's layout
     * up to now.  Done first, and at most every 100 ms: the query layout holds
     * one document, and a frame's own, below, replaces it. */
    unsigned long long now = (unsigned long long)page_clock_now_ms();
    static int every = -1;
    if (every < 0) { const char *e = getenv("CYBER_FRAME_CHECK_MS"); every = e && *e ? atoi(e) : 100; }
    bool check = seen_rendered != changes && now - last >= (unsigned long long)every;
    /* (from the page's last frame's layout when one was built since the last look: forcing a layout of its own here
     * every 100 ms while the page changed was ~10 ms of each YouTube playlist switch before its video played, and
     * more in the long task after; one forced at most every second when no frame comes.  CYBER_FRAME_CHECK_FROM_FRAME=0:
     * always forced, as before) */
    static int from_env = -1;
    if (from_env < 0) { const char *e = getenv("CYBER_FRAME_CHECK_FROM_FRAME"); from_env = !(e && e[0] == '0'); }
    extern uint64_t g_frame_built_n, g_frame_built_req;
    extern bool page_frame_box_info(uint32_t id, bool *rendered, double *w, double *h, double *zoom);
    static uint64_t used_frame_n;
    static unsigned long long last_forced;
    bool from_frame = false;
    if (check && from_env) {
        if (g_frame_built_n != used_frame_n && g_frame_built_req > seen_rendered) from_frame = true;
        else if (now - last_forced < 1000) check = false;
    }
    /* (too soon: a turn must still come for it, on an idle page too) */
    if (seen_rendered != changes && !check) timer_anim_wake(g_frames->parent);
    if (check && from_frame) {
        bool all_ = true;
        for (Frame *f = g_frames; f && all_; f = f->next) {
            if (f->dead || f->popup || !f->ctx || f->state != FRAME_LOADED) continue;
            bool r_; double w_, h_, z_;
            /* (a frame inside a frame: its box is in that frame's document, not the page's) */
            extern JSContextHandle page_engine_context(void);
            if (f->parent != page_engine_context() || !page_frame_box_info(f->iframe, &r_, &w_, &h_, &z_)) all_ = false;
        }
        if (!all_) from_frame = false;
    }
    if (check && from_frame) {
        last = now;
        used_frame_n = g_frame_built_n;
        seen_rendered = g_frame_built_req;
        for (Frame *f = g_frames; f; f = f->next) {
            if (f->dead || f->popup || !f->ctx || f->state != FRAME_LOADED) continue;
            bool r_; double w_, h_, z_;
            page_frame_box_info(f->iframe, &r_, &w_, &h_, &z_);
            f->hidden = !r_;
            f->box_w = r_ ? w_ : 0.0;
            f->box_h = r_ ? h_ : 0.0;
            f->zoom = z_;
        }
        if (seen_rendered != changes) timer_anim_wake(g_frames->parent);
    } else if (check) {
        last = now;
        last_forced = now;
        seen_rendered = changes;
        for (Frame *f = g_frames; f; f = f->next) {
            if (f->dead || f->popup || !f->ctx || f->state != FRAME_LOADED) continue;
            /* (what it reads are sizes: rendered, its content box, its zoom -- a transform elsewhere changes none) */
            layout_api_update_sizes(f->parent);
            if (layout_query_valid()) {
                f->hidden = !layout_query_rendered(f->iframe);
                f->box_w = f->box_h = 0.0;
                layout_query_content_size(f->iframe, &f->box_w, &f->box_h);
                f->zoom = layout_query_zoom(f->iframe);
            }
        }
    }
    for (Frame *f = g_frames; f; f = f->next) {
        if (f->dead || f->popup || !f->ctx || f->state != FRAME_LOADED) continue;
        /* (the page's frames lay out only the main document: a change in a
         * frame's own is seen here, and a transition it starts with it) */
        /* (not while its element isn't rendered, as Chrome leaves a display:none frame unrendered: the change stays
         *  marked for when it is. The query layout holds one document, so each such run cost the page's next query a
         *  layout from nothing: Gemini's hidden account widget changed on every turn, ~30 of them, 0.4 s of its load) */
        if (f->doc && dom_valid(f->doc) && !f->hidden && (g_dom.flags[dom_slot(f->doc)] & DOMF_DOC_CHANGED)) {
            g_dom.flags[dom_slot(f->doc)] &= (uint16_t)~DOMF_DOC_CHANGED;
            layout_api_run(f->ctx);
        }
        GCValue fn = JS_GetPropertyStr(f->ctx, JS_GetGlobalObject(f->ctx), "__cyberFrameResized");
        if (!JS_IsFunction(f->ctx, fn)) continue;
        GCValue args[4] = { check ? JS_NewBool(f->ctx, f->hidden) : JS_UNDEFINED,
                            JS_NewFloat64(f->ctx, check ? f->box_w : 0.0), JS_NewFloat64(f->ctx, check ? f->box_h : 0.0) };
        args[3] = JS_NewFloat64(f->ctx, check ? f->zoom : 0.0);
        GCValue rr = JS_Call(f->ctx, fn, JS_UNDEFINED, 4, args);
        if (JS_IsException(rr)) JS_GetException(f->ctx);
        else if (JS_IsBool(rr) && JS_ToBool(f->ctx, rr)) {
            /* (a new size: its images' srcset picks looked at again, HTML "react to environment changes") */
            extern void image_api_env_changed(void);
            extern void image_api_env_scan(JSContextHandle ctx);
            image_api_env_changed();
            image_api_env_scan(f->ctx);
        }
    }
    return 0;
}

int frame_api_process(void) {
    if (g_processing || g_frames_held || (!g_frames && !g_messages)) return 0;
    g_processing = true;
    int done = deliver_messages();
    /* (frames loaded in one turn: about 40 ms of them, the rest in the turns after.  A page whose ad frames each make
     * more (cookie syncs) had every one loaded in the turn that found them, the page's own parsing and scripts held up
     * for tens of seconds; Chrome loads them elsewhere.  CYBER_FRAME_BUDGET_MS, 0: all of them, as before) */
    static long budget = -2;
    if (budget == -2) { const char *e = cyber_getenv("CYBER_FRAME_BUDGET_MS"); budget = e ? atol(e) : 40; }
    unsigned long long t_end = budget > 0 ? platform_get_time_ms() + (unsigned long long)budget : 0;
    for (Frame **pp = &g_frames; *pp; ) {
        Frame *f = *pp;
        if (!dom_valid(f->iframe) || f->closing || (!f->popup && !dom_is_connected(f->iframe))) {
            /* the iframe left its document: its browsing context goes, its document and its frames' unloaded first
             * (pagehide and unload, HTML "destroy a child navigable"; a keepalive fetch from them still goes) */
            if (SAFE_VALID(f->ctx) && f->state == FRAME_LOADED && !f->dead) frame_unload_tree(f);
            frame_fetch_drop(f);
            frame_discard_realm(f);
            frame_history_free(f);
            *pp = f->next;
            free(f->vt_carry);
            free(f);
            continue;
        }
        if (f->state == FRAME_PENDING && parent_scripts_pending(f)) {
            pp = &f->next;
            continue;
        }
        /* (an http(s) navigation in a service worker's scope: its fetch event first, the load once it answers) */
        if (f->state == FRAME_PENDING && f->sw_state == 1) { pp = &f->next; continue; }
        if (f->state == FRAME_PENDING && f->sw_state == 0 && !strncmp(f->url, "http", 4) && SAFE_VALID(f->parent)) {
            GCValue fn = JS_GetPropertyStr(f->parent, JS_GetGlobalObject(f->parent), "__cyberSwNavigate");
            if (JS_IsFunction(f->parent, fn)) {
                /* (and the navigation's referrer and policy: the initiating document's) */
                const char *pl_ = f->initpol[0] ? f->initpol : !f->popup && dom_valid(f->iframe) ? dom_get_attr_str(f->iframe, "referrerpolicy") : NULL;
                /* (a form's POST: its method, body, type and origin for the fetch event's request) */
                GCValue a[9] = { JS_NewString(f->parent, f->url), JS_NewInt32(f->parent, (int32_t)f->id),
                                 JS_NewString(f->parent, f->referrer), JS_NewString(f->parent, pl_ ? pl_ : ""),
                                 JS_NewString(f->parent, f->post_body ? "POST" : "GET"),
                                 f->post_body ? JS_NewArrayBufferCopy(f->parent, f->post_body, f->post_len) : JS_NULL,
                                 JS_NewString(f->parent, f->post_body ? (f->post_type[0] ? f->post_type : "application/x-www-form-urlencoded") : ""),
                                 JS_NewString(f->parent, f->post_body ? f->post_origin : ""),
                                 JS_NewString(f->parent, f->init_origin) };
                GCValue r = JS_Call(f->parent, fn, JS_UNDEFINED, 9, a);
                if (JS_IsException(r)) { JS_GetException(f->parent); r = JS_FALSE; }
                if (JS_ToBool(f->parent, r) > 0) {
                    f->sw_state = 1;
                    snprintf(f->sw_url, sizeof f->sw_url, "%s", f->url);
                    pp = &f->next;
                    continue;
                }
            }
        }
        /* (its document coming on a thread of its own: loaded once it is in) */
        if (f->nf && (f->state != FRAME_PENDING || strcmp(f->nf->url, f->url))) frame_fetch_drop(f);
        if (f->state == FRAME_PENDING && (f->nf || frame_fetch_start(f)) && !frame_fetch_done(f)) { pp = &f->next; continue; }
        if (f->state == FRAME_PENDING) {
            if (t_end && done > 0 && platform_get_time_ms() >= t_end) break;
            frame_load(f);
            done++;
            pp = &g_frames;         /* (scripts may have changed the list) */
            continue;
        }
        pp = &f->next;
    }
    g_processing = false;
    return done;
}

/* The window of the index-th child frame of realm ctx's document
 * (window[index]); 0 for none. */
uint32_t frame_indexed_child(JSContextHandle ctx, uint32_t index) {
    Frame *f = index <= 0x7fffffffu ? child_frame(ctx, (int)index, NULL) : NULL;
    return f ? f->id : 0;
}

/* A frame whose about:blank document isn't made yet gets it now, when its
 * window or document is asked for (HTML makes an iframe's initial
 * about:blank document as it is inserted; here the event loop does, unless
 * script looks first). */
static void frame_ensure(Frame *f) {
    if (!f || f->state != FRAME_PENDING || g_processing || SAFE_VALID(f->ctx)) return;
    if (!dom_valid(f->iframe) || (!f->popup && !dom_is_connected(f->iframe))) return;
    if (parent_scripts_pending(f)) return;
    g_processing = true;
    /* (srcdoc, and a URL, come in a task, as a navigation; until then the window asked
     * for is the initial about:blank's, which then goes on as theirs, or is replaced) */
    if (!strncmp(f->url, "about:srcdoc", 12) || strncmp(f->url, "about:", 6) != 0) {
        char target[sizeof f->url];
        snprintf(target, sizeof target, "%s", f->url);
        snprintf(f->url, sizeof f->url, "about:blank");
        g_frame_initial_only = true;
        frame_load(f);
        g_frame_initial_only = false;
        snprintf(f->url, sizeof f->url, "%s", target);
        f->state = FRAME_PENDING;
    } else {
        frame_load(f);
    }
    g_processing = false;
}

bool frame_api_pending(void) {
    for (Frame *f = g_frames; f; f = f->next)
        if (f->state == FRAME_PENDING && !parent_scripts_pending(f) && !(f->nf && !frame_fetch_done(f))) return true;
    return g_messages != NULL;
}

/* ---- HTMLIFrameElement ---- */

static GCValue js_iframe_get_content_window(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    Frame *f = frame_of_iframe(dom_node_of(this_val));
    frame_ensure(f);
    return f && SAFE_VALID(f->ctx) && !f->dead ? window_seen_from(ctx, f->id) : JS_NULL;
}

static GCValue js_iframe_get_content_document(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    Frame *f = frame_of_iframe(dom_node_of(this_val));
    frame_ensure(f);
    if (!f || !SAFE_VALID(f->ctx) || f->dead || !realms_same_origin(ctx, f->ctx)) return JS_NULL;
    return JS_GetPropertyStr(f->ctx, JS_GetGlobalObject(f->ctx), "document");
}

static bool g_src_setter;      /* (the src / srcdoc IDL setters navigate themselves) */
/* An iframe's or frame's src set or changed, or its srcdoc set, changed or removed, by its content attribute (setAttribute
 * and the rest): its attributes processed again, a navigation (HTML 4.8.5 "process the iframe attributes"). */
void frame_api_attr_changed(JSContextHandle ctx, NodeId n, const char *name, const char *new_value) {
    if (g_src_setter || !n || !dom_is_connected(n)) return;
    bool src = !strcasecmp(name, "src"), srcdoc = !strcasecmp(name, "srcdoc");
    if (!src && !srcdoc) return;
    bool is_ifr = !strcmp(dom_local_name(n), "iframe");
    if (!is_ifr && !(src && !strcmp(dom_local_name(n), "frame"))) return;
    if (src && !new_value) return;
    NodeId realm_doc = dom_node_of(JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "document"));
    if (dom_owner(n) != realm_doc) return;
    if (dom_get_attr_str(n, "srcdoc") && is_ifr) {
        frame_navigate(ctx, n, "about:srcdoc");
        return;
    }
    const char *s = dom_get_attr_str(n, "src");
    if (!s || !s[0]) { frame_navigate(ctx, n, "about:blank"); return; }
    char *base = realm_url(ctx);
    char *abs = wurl_resolve(base, s);
    free(base);
    frame_navigate(ctx, n, abs ? abs : s);
    free(abs);
}

static GCValue js_iframe_get_srcdoc(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    const char *v = dom_get_attr_str(dom_node_of(this_val), "srcdoc");
    return JS_NewString(ctx, v ? v : "");
}

static GCValue js_iframe_set_srcdoc(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    NodeId n = dom_node_of(this_val);
    GCValue set = JS_GetPropertyStr(ctx, this_val, "setAttribute");
    GCValue args[2] = { JS_NewString(ctx, "srcdoc"), argc > 0 ? argv[0] : JS_UNDEFINED };
    if (JS_IsException(args[1])) return args[1];
    g_src_setter = true;
    GCValue r = JS_IsFunction(ctx, set) ? JS_Call(ctx, set, this_val, 2, args) : JS_UNDEFINED;
    g_src_setter = false;
    if (JS_IsException(r)) return r;
    if (n && dom_is_connected(n)) frame_navigate(ctx, n, "about:srcdoc");
    return JS_UNDEFINED;
}

static GCValue js_iframe_get_src(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)argc; (void)argv;
    NodeId n = dom_node_of(this_val);
    const char *src = dom_get_attr_str(n, "src");
    if (!src) return JS_NewString(ctx, "");
    char *base = realm_url(ctx);
    /* (non-ASCII in its query: in the document's encoding) */
    char *lq = NULL;
    for (const char *c = src; *c; c++) {
        if ((unsigned char)*c < 0x80) continue;
        extern char *url_legacy_query(const char *in, const char *enc);
        GCValue od = JS_GetPropertyStr(ctx, this_val, "ownerDocument");
        GCValue cs = JS_IsObject(od) ? JS_GetPropertyStr(ctx, od, "characterSet") : JS_UNDEFINED;
        const char *css = JS_IsString(cs) ? JS_ToCString(ctx, cs) : NULL;
        if (css) lq = url_legacy_query(src, css);
        break;
    }
    char *abs = wurl_resolve(base, lq ? lq : src);
    free(base);
    GCValue r = JS_NewString(ctx, abs ? abs : src);
    free(abs);
    free(lq);
    return r;
}

static GCValue js_iframe_set_src(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    NodeId n = dom_node_of(this_val);
    GCValue v = argc > 0 ? argv[0] : JS_UNDEFINED;
    const char *s = JS_ToCString(ctx, v);
    if (!s) return JS_EXCEPTION;
    GCValue set = JS_GetPropertyStr(ctx, this_val, "setAttribute");
    GCValue args[2] = { JS_NewString(ctx, "src"), JS_NewString(ctx, s) };
    if (JS_IsFunction(ctx, set)) {
        g_src_setter = true;
        GCValue r = JS_Call(ctx, set, this_val, 2, args);
        g_src_setter = false;
        if (JS_IsException(r)) return r;
    }
    /* (no browsing context in a document without one) */
    NodeId realm_doc = dom_node_of(JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "document"));
    if (n && dom_is_connected(n) && dom_owner(n) == realm_doc) {
        char *base = realm_url(ctx);
        char *abs = wurl_resolve(base, s);
        free(base);
        frame_navigate(ctx, n, abs ? abs : s);
        free(abs);
    }
    return JS_UNDEFINED;
}

bool g_frame_blank_now;

/* A subtree was inserted into a connected tree (parsed, or by script):
 * each iframe in it without a browsing context yet navigates to its src, or
 * to about:blank (at once when g_frame_blank_now; srcdoc aside). */
void frame_api_on_connect(JSContextHandle ctx, NodeId subtree) {
    static CssAtom iframe_tag, frame_tag, object_tag, embed_tag;
    if (!iframe_tag) {
        css_atom_reserve(4);
        iframe_tag = css_atom_intern("iframe", 6);
        frame_tag = css_atom_intern("frame", 5);
        object_tag = css_atom_intern("object", 6);
        embed_tag = css_atom_intern("embed", 5);
    }
    if (!dom_valid(subtree)) return;
    /* (only in a document with a browsing context: the realm's own, not one
     * made by createHTMLDocument or DOMParser) */
    NodeId realm_doc = dom_node_of(JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "document"));
    if (!realm_doc || dom_id_of(dom_tree_root_slot(dom_slot(subtree))) != realm_doc) return;
    for (NodeId n = subtree; n; ) {
        /* (an object or embed of an HTML document is a frame too) */
        if (dom_kind(n) == DOM_K_ELEMENT && (dom_tag(n) == object_tag || dom_tag(n) == embed_tag) && !frame_of_iframe(n)) {
            const char *src = dom_get_attr_str(n, dom_tag(n) == object_tag ? "data" : "src");
            const char *ty = dom_get_attr_str(n, "type");
            size_t sl = src ? strlen(src) : 0;
            const char *q = src ? strpbrk(src, "?#") : NULL;
            if (q) sl = (size_t)(q - src);
            bool html = (ty && (!strncasecmp(ty, "text/html", 9) || !strncasecmp(ty, "application/xhtml", 17))) ||
                        (!ty && sl > 4 && (!strncasecmp(src + sl - 5, ".html", 5) || !strncasecmp(src + sl - 4, ".htm", 4) || !strncasecmp(src + sl - 4, ".xht", 4) || (sl > 6 && !strncasecmp(src + sl - 6, ".xhtml", 6))));
            /* (an embed of an SVG document, or of a URL whose type only its response tells, not an image's, media's or a
             * plugin's by its extension: a navigable too, HTML "the embed element" setup steps) */
            if (!html && src && src[0] && dom_tag(n) == embed_tag) {
                if (ty) html = !strncasecmp(ty, "image/svg+xml", 13);
                else {
                    const char *dot = NULL;
                    for (const char *p = src; p < src + sl; p++) { if (*p == '/') dot = NULL; else if (*p == '.') dot = p; }
                    static const char *const media[] = { ".png", ".jpg", ".jpeg", ".gif", ".webp", ".bmp", ".ico", ".avif", ".apng",
                                                         ".mp4", ".webm", ".ogg", ".ogv", ".oga", ".mp3", ".wav", ".m4a", ".swf",
                                                         ".pdf", ".flv", ".mov", ".js", ".css", ".txt", NULL };
                    bool known = false;
                    for (int k = 0; dot && media[k] && !known; k++) known = (size_t)(src + sl - dot) == strlen(media[k]) && !strncasecmp(dot, media[k], strlen(media[k]));
                    html = !known && strncasecmp(src, "data:", 5) && strncasecmp(src, "javascript:", 11);
                }
            }
            if (src && src[0] && html) {
                char *base = realm_url(ctx);
                char *abs = wurl_resolve(base, src);
                free(base);
                frame_navigate(ctx, n, abs ? abs : src);
                free(abs);
            } else if (src && src[0] && dom_tag(n) == object_tag &&
                       strncasecmp(src, "data:", 5) && strncasecmp(src, "javascript:", 11)) {
                /* (an object of a type no navigable is for: its resource fetched as an object's, then load or error, HTML
                 * "the object element" steps; no plugins here, so its fallback shows) */
                char *base = realm_url(ctx);
                char *abs = wurl_resolve(base, src);
                free(base);
                const char *u_ = abs ? abs : src;
                /* (an image one not rendered, display none: not loaded, as browsers leave it) */
                bool hidden_ = false;
                if (ty && !strncasecmp(ty, "image/", 6)) {
                    static const char dn_js[] = "(function (el) { try { return getComputedStyle(el).display === 'none'; } catch (e) { return false; } })";
                    GCValue dfn = JS_Eval(ctx, dn_js, sizeof dn_js - 1, "<object_shown>", JS_EVAL_TYPE_GLOBAL);
                    GCValue dav = dom_js(ctx, n);
                    if (JS_IsFunction(ctx, dfn)) { GCValue dr = JS_Call(ctx, dfn, JS_UNDEFINED, 1, &dav); if (JS_IsException(dr)) JS_GetException(ctx); else hidden_ = JS_ToBool(ctx, dr) > 0; }
                    else JS_GetException(ctx);
                }
                if (!hidden_ && !strncmp(u_, "http", 4)) {
                    http_note_url_destination(u_, "object");
                    HttpBuffer ob = {0};
                    char oerr[256] = {0};
                    bool ok_ = http_get_to_memory(u_, &ob, oerr, sizeof oerr);
                    int st_ = 0;
                    if (ob.headers && !strncmp(ob.headers, "HTTP/", 5)) { const char *sp_ = strchr(ob.headers, ' '); if (sp_) st_ = atoi(sp_ + 1); }
                    http_free_buffer(&ob);
                    bool good_ = ok_ && (!st_ || (st_ >= 200 && st_ < 300));
                    static const char fire_js[] =
                        "(function (el, ok) { setTimeout(function () { var e = new Event(ok ? 'load' : 'error');"
                        " if (window.__cyberDispatchTrusted) __cyberDispatchTrusted(el, e); else el.dispatchEvent(e); }, 0); })";
                    GCValue fn = JS_Eval(ctx, fire_js, sizeof fire_js - 1, "<object_load>", JS_EVAL_TYPE_GLOBAL);
                    GCValue av[2] = { dom_js(ctx, n), good_ ? JS_TRUE : JS_FALSE };
                    if (JS_IsFunction(ctx, fn)) { GCValue r_ = JS_Call(ctx, fn, JS_UNDEFINED, 2, av); if (JS_IsException(r_)) JS_GetException(ctx); }
                    else JS_GetException(ctx);
                }
                free(abs);
            }
        }
        if (dom_kind(n) == DOM_K_ELEMENT && (dom_tag(n) == iframe_tag || dom_tag(n) == frame_tag) && !frame_of_iframe(n)) {
            const char *src = dom_get_attr_str(n, "src");
            if (dom_get_attr_str(n, "srcdoc")) {
                frame_navigate(ctx, n, "about:srcdoc");
            } else if (src && src[0]) {
                char *base = realm_url(ctx);
                char *abs = wurl_resolve(base, src);
                free(base);
                frame_navigate(ctx, n, abs ? abs : src);
                free(abs);
            } else {
                frame_navigate(ctx, n, "about:blank");
                Frame *f = frame_of_iframe(n);
                if (g_frame_blank_now && f && f->state == FRAME_PENDING) { g_frame_blank_sync = true; frame_load(f); g_frame_blank_sync = false; }
            }
        }
        /* Document order within the subtree. */
        if (dom_first_child(n)) { n = dom_first_child(n); continue; }
        while (n && n != subtree && !dom_next_sibling(n)) n = dom_parent(n);
        if (!n || n == subtree) break;
        n = dom_next_sibling(n);
    }
}

/* A frame's location set: it navigates, unless only the fragment differs
 * (false: the location takes it as it is). */
static GCValue js_frame_navigate_to(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    Frame *f = frame_of_realm(ctx);
    const char *u = argc ? JS_ToCString(ctx, argv[0]) : NULL;
    if (!f || !u) return JS_FALSE;
    char *base = realm_url(ctx);
    /* (an about:blank or about:srcdoc document: URLs against its fallback base URL, its creator's) */
    char *rbase = NULL;
    if (!strncmp(base, "about:", 6)) {
        rbase = f->fallback_base[0] ? strdup(f->fallback_base) : SAFE_VALID(f->parent) ? realm_url(f->parent) : NULL;
    }
    char *abs = wurl_resolve(rbase ? rbase : base, u);
    free(rbase);
    const char *to = abs ? abs : u, *hash = strchr(to, '#');
    size_t n = hash ? (size_t)(hash - to) : strlen(to), bn = strcspn(base, "#");
    bool same = hash && n == bn && !strncmp(to, base, n);
    bool reload = argc > 1 && JS_ToBool(ctx, argv[1]);
    if (reload) same = false;     /* (a reload) */
    /* (the initial about:blank's reload, with its navigation still to come: nothing) */
    if (reload && f->state == FRAME_PENDING && !strncmp(base, "about:blank", 11) && strncmp(f->url, "about:blank", 11)) {
        free(abs);
        free(base);
        JS_FreeCString(ctx, u);
        return JS_TRUE;
    }
    if (!same) {
        snprintf(f->url, sizeof(f->url), "%s", to);
        frame_referrer_from(f, ctx);
        f->state = FRAME_PENDING;
    }
    free(abs);
    free(base);
    JS_FreeCString(ctx, u);
    return same ? JS_FALSE : JS_TRUE;
}

/* (HTML's "tokenize the features argument": the value of one feature, lowercased name, or NULL if absent) */
static bool feat_sep(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r' || c == '=' || c == ','; }
static bool feat_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r'; }
static bool feat_get(const char *in, const char *want, char *val, size_t cap) {
    bool found = false;
    const char *p = in;
    while (*p) {
        char name[64]; size_t nn = 0;
        val[0] = 0;
        while (*p && feat_sep(*p)) p++;
        while (*p && !feat_sep(*p)) { if (nn + 1 < sizeof name) name[nn++] = (char)tolower((unsigned char)*p); p++; }
        name[nn] = 0;
        if (!strcmp(name, "screenx")) strcpy(name, "left");
        else if (!strcmp(name, "screeny")) strcpy(name, "top");
        else if (!strcmp(name, "innerwidth")) strcpy(name, "width");
        else if (!strcmp(name, "innerheight")) strcpy(name, "height");
        while (*p && *p != '=') { if (*p == ',' || !feat_sep(*p)) break; p++; }
        char v[256]; size_t vn = 0;
        if (*p && feat_sep(*p)) {
            while (*p && feat_sep(*p)) { if (*p == ',') break; p++; }
            while (*p && !feat_sep(*p)) { if (vn + 1 < sizeof v) v[vn++] = *p; p++; }
        }
        v[vn] = 0;
        if (nn && !strcmp(name, want)) { snprintf(val, cap, "%s", v); found = true; }
    }
    if (found) return true;
    val[0] = 0;
    return false;
}
/* ("parse a boolean feature": empty, yes or true; else an integer not 0) */
static bool feat_bool(const char *in, const char *want) {
    char v[256];
    if (!feat_get(in, want, v, sizeof v)) return false;
    if (!v[0] || !strcasecmp(v, "yes") || !strcasecmp(v, "true")) return true;
    const char *q = v;
    while (feat_ws(*q)) q++;
    if (*q == '+' || *q == '-') q++;
    if (!isdigit((unsigned char)*q)) return false;
    return strtol(v, NULL, 10) != 0;
}

/* Popups in tab processes of their own (proc/tab_main.c sets the hooks):
 * window.open of a URL from the page's top-level window asks the UI for a
 * popup tab, named here by a key; the window it returns is a stand-in
 * (__cyberRemoteWindow, platform_api.js) that posts through the UI.
 * g_tab_has_opener: this tab is such a popup, its opener key 0. */
uint32_t (*g_tab_popup_hook)(uint32_t key, const char *url);
void (*g_tab_post_hook)(uint32_t key, const char *target, const char *source, const char *json, size_t json_len);
void (*g_tab_popup_close_hook)(uint32_t key);
bool g_tab_has_opener;
#define REMOTE_NAMES 16
#define PROTO_POST_MAX_ENGINE 15000   /* (proto.h PROTO_POST_MAX) */
static struct { char name[128]; uint32_t key; } g_remote_names[REMOTE_NAMES];   /* (named popups: opened again, the same one) */
static uint32_t g_remote_next_key = 1;

static GCValue remote_popup_open(JSContextHandle ctx, const char *to, const char *name, bool noopener) {
    if (!g_tab_popup_hook || ctx != g_js_context) return JS_NULL;
    bool named = name[0] && strcasecmp(name, "_blank") && !noopener && strlen(name) < sizeof g_remote_names[0].name;
    uint32_t key = 0;
    if (named) for (int i = 0; i < REMOTE_NAMES; i++) if (g_remote_names[i].key && !strcmp(g_remote_names[i].name, name)) key = g_remote_names[i].key;
    bool fresh = !key;
    if (fresh) key = g_remote_next_key++;
    if (!g_tab_popup_hook(key, to)) return JS_NULL;
    if (fresh && named) {
        int slot = (int)(key % REMOTE_NAMES);
        snprintf(g_remote_names[slot].name, sizeof g_remote_names[slot].name, "%s", name);
        g_remote_names[slot].key = key;
    }
    if (noopener) return JS_NULL;
    GCValue fn = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyberRemoteWindow");
    if (!JS_IsFunction(ctx, fn)) return JS_NULL;
    GCValue a = JS_NewInt32(ctx, (int32_t)key);
    return JS_Call(ctx, fn, JS_UNDEFINED, 1, &a);
}

/* (a popup gone: its name free again) */
void frame_api_remote_gone(uint32_t key) {
    for (int i = 0; i < REMOTE_NAMES; i++) if (g_remote_names[i].key == key) g_remote_names[i].key = 0;
}

/* __cyberRemotePost(key, json, targetOrigin, sourceOrigin) */
static GCValue js_remote_post(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (!g_tab_post_hook || ctx != g_js_context || argc < 4) return JS_FALSE;
    uint32_t key = 0;
    if (JS_ToUint32(ctx, &key, argv[0])) return JS_EXCEPTION;
    size_t jn = 0;
    const char *j = JS_ToCStringLen(ctx, &jn, argv[1]), *t = JS_ToCString(ctx, argv[2]), *s = JS_ToCString(ctx, argv[3]);
    bool ok = j && t && s && jn + strlen(t) + strlen(s) <= PROTO_POST_MAX_ENGINE;
    if (ok) g_tab_post_hook(key, t, s, j, jn);
    if (j) JS_FreeCString(ctx, j);
    if (t) JS_FreeCString(ctx, t);
    if (s) JS_FreeCString(ctx, s);
    if (!ok && j && t && s) return throw_dom_exception(ctx, "DataCloneError", "Failed to execute 'postMessage' on 'Window': The message is too large to send to another tab.");
    return JS_NewBool(ctx, ok);
}

/* __cyberRemoteClose(key): close popup key (0: this tab, a popup its opener's script opened) */
static GCValue js_remote_close(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    uint32_t key = 0;
    if (argc > 0 && JS_ToUint32(ctx, &key, argv[0])) return JS_EXCEPTION;
    if (!g_tab_popup_close_hook || ctx != g_js_context || (key == 0 && !g_tab_has_opener)) return JS_FALSE;
    g_tab_popup_close_hook(key);
    return JS_TRUE;
}

/* __cyberHasOpener(): this is a popup tab's top-level window, its opener in another tab */
static GCValue js_has_opener(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    return JS_NewBool(ctx, g_tab_has_opener && ctx == g_js_context);
}

/* window.open: only an empty window, a browsing context with no element in
 * a document (a page with a URL for one gets none: as a blocked popup). */
static GCValue js_window_open(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    char *to = NULL;
    bool remote = false;
    if (argc > 0 && !JS_IsUndefined(argv[0])) {
        const char *u = JS_ToCString(ctx, argv[0]);
        if (!u) return JS_EXCEPTION;
        bool blank = !u[0] || !strcmp(u, "about:blank");
        /* (a URL that does not parse: a SyntaxError, before anything opens; HTML "window open steps" 4) */
        if (!blank) {
            GCValue Uc = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "URL");
            if (JS_IsFunction(ctx, Uc)) {
                char *b0 = realm_url(ctx);
                GCValue ua[2] = { JS_NewString(ctx, u), JS_NewString(ctx, b0 ? b0 : "about:blank") };
                free(b0);
                GCValue ur = JS_CallConstructor(ctx, Uc, 2, ua);
                if (JS_IsException(ur)) {
                    JS_GetException(ctx);
                    JS_FreeCString(ctx, u);
                    return throw_dom_exception(ctx, "SyntaxError", "Failed to execute 'open' on 'Window': Unable to open a window with invalid URL.");
                }
            }
        }
        /* (with a URL: a popup tab of its own (remote_popup_open), or in this process where the tests' runs allow it) */
        if (!blank) {
            remote = !cyber_getenv("CYBER_ALLOW_POPUPS");
            if (remote && (!g_tab_popup_hook || ctx != g_js_context)) { JS_FreeCString(ctx, u); return JS_NULL; }
            char *base = realm_url(ctx);
            /* (its query in the document's encoding, URL parsing's encoding override) */
            char *lq = NULL;
            {
                bool wide = false;
                for (const unsigned char *p = (const unsigned char *)u; *p && !wide; p++) wide = *p >= 0x80;
                GCValue dv = wide ? JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "document") : JS_UNDEFINED;
                GCValue cs = JS_IsObject(dv) ? JS_GetPropertyStr(ctx, dv, "characterSet") : JS_UNDEFINED;
                const char *c = JS_IsString(cs) ? JS_ToCString(ctx, cs) : NULL;
                extern char *url_legacy_query(const char *in, const char *enc);
                if (c && strcasecmp(c, "UTF-8")) lq = url_legacy_query(u, c);
            }
            to = wurl_resolve(base, lq ? lq : u);
            free(lq);
            free(base);
        }
        JS_FreeCString(ctx, u);
    }
    bool noopener = false;
    char features[512] = "";
    if (argc > 2 && !JS_IsUndefined(argv[2])) {
        const char *feat = JS_ToCString(ctx, argv[2]);
        if (feat) {
            snprintf(features, sizeof features, "%s", feat);
            noopener = feat_bool(feat, "noopener") || feat_bool(feat, "noreferrer");
            JS_FreeCString(ctx, feat);
        }
    }
    /* (a target name: a navigable of that name gets the URL, a child frame first; "_self" this one; else a new popup with it) */
    char tname[256] = "";
    if (argc > 1 && !JS_IsUndefined(argv[1])) {
        const char *tn = JS_ToCString(ctx, argv[1]);
        if (tn) { snprintf(tname, sizeof tname, "%s", tn); JS_FreeCString(ctx, tn); }
    }
    if (tname[0] && strcasecmp(tname, "_blank") && !noopener) {
        Frame *hit = NULL;
        if (!strcasecmp(tname, "_self")) {
            if (to) {
                GCValue loc = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "location");
                if (JS_IsObject(loc)) { GCValue r = JS_SetPropertyStr(ctx, loc, "href", JS_NewString(ctx, to)) < 0 ? JS_EXCEPTION : JS_UNDEFINED; if (JS_IsException(r)) JS_GetException(ctx); }
                free(to);
            }
            return JS_GetGlobalObject(ctx);
        }
        uint32_t cid = frame_named_child(ctx, tname, strlen(tname));
        for (Frame *q = g_frames; q && !hit; q = q->next) if (cid && q->id == cid) hit = q;
        for (Frame *q = g_frames; q && !hit; q = q->next) {
            if (!SAFE_VALID(q->ctx) || q->dead || q->closing) continue;
            GCValue nm = JS_GetPropertyStr(q->ctx, JS_GetGlobalObject(q->ctx), "name");
            const char *ns = JS_IsString(nm) ? JS_ToCString(q->ctx, nm) : NULL;
            if (ns && !strcmp(ns, tname)) hit = q;
            if (ns) JS_FreeCString(q->ctx, ns);
        }
        if (hit) {
            if (to) { snprintf(hit->url, sizeof(hit->url), "%s", to); frame_referrer_from(hit, ctx); hit->state = FRAME_PENDING; free(to); }
            return SAFE_VALID(hit->ctx) ? window_seen_from(ctx, hit->id) : JS_NULL;
        }
    }
    if (remote && to) {
        GCValue r = remote_popup_open(ctx, to, tname, noopener);
        free(to);
        return r;
    }
    GCValue g = JS_GetGlobalObject(ctx), doc = JS_GetPropertyStr(ctx, g, "document");
    GCValue create = JS_IsObject(doc) ? JS_GetPropertyStr(ctx, doc, "createElement") : JS_UNDEFINED;
    if (!JS_IsFunction(ctx, create)) return JS_NULL;
    GCValue tag = JS_NewString(ctx, "iframe");
    GCValue el = JS_Call(ctx, create, doc, 1, &tag);
    if (JS_IsException(el)) return el;
    NodeId n = dom_node_of(el);
    if (!n) return JS_NULL;
    /* (what keeps its element) */
    GCValue keep = JS_GetPropertyStr(ctx, g, "__cyberPopups");
    if (!JS_IsObject(keep)) {
        keep = JS_NewArray(ctx);
        JS_DefinePropertyValueStr(ctx, g, "__cyberPopups", keep, JS_PROP_CONFIGURABLE);
    }
    uint32_t have = 0;
    JS_ToUint32(ctx, &have, JS_GetPropertyStr(ctx, keep, "length"));
    JS_SetPropertyUint32(ctx, keep, have, el);
    frame_navigate(ctx, n, "about:blank");
    Frame *f = frame_of_iframe(n);
    if (!f) return JS_NULL;
    f->popup = true;
    f->noopener = noopener;
    snprintf(f->features, sizeof f->features, "%s", features);
    /* (its window now, even from a task the frames' processing runs, a message event's: window.open returns it) */
    {
        bool was = g_processing;
        g_processing = false;
        frame_ensure(f);
        g_processing = was;
    }
    /* (its name: the target's) */
    if (tname[0] && strcasecmp(tname, "_blank")) {
        snprintf(f->wname, sizeof f->wname, "%s", tname);
        if (SAFE_VALID(f->ctx)) JS_SetPropertyStr(f->ctx, JS_GetGlobalObject(f->ctx), "name", JS_NewString(f->ctx, tname));
    }
    /* (its initial document first, as the opener can reach it at once) */
    if (to) {
        snprintf(f->url, sizeof(f->url), "%s", to);
        if (!noopener) frame_referrer_from(f, ctx);
        f->state = FRAME_PENDING;
        free(to);
    }
    if (noopener) return JS_NULL;
    return SAFE_VALID(f->ctx) ? window_seen_from(ctx, f->id) : JS_NULL;
}

/* Input into a frame's document, whatever its origin (the page gets no way
 * into it: numbers go in, nothing comes out).  No method: is there a window
 * there to take it? */
static GCValue js_input_into(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    NodeId n = argc > 0 && JS_IsObject(argv[0]) ? dom_node_of(argv[0]) : DOM_NULL;
    Frame *f = n ? frame_of_iframe(n) : NULL;
    if (f) frame_ensure(f);
    if (!f || f->dead || !SAFE_VALID(f->ctx)) return JS_FALSE;
    GCValue input = JS_GetPropertyStr(f->ctx, JS_GetGlobalObject(f->ctx), "__cyberInput");
    if (!JS_IsObject(input)) return JS_FALSE;
    if (argc < 2) return JS_TRUE;
    static const char *const methods[] = { "move", "down", "up", "wheel", "touchDown", "touchMove", "touchUp", NULL };
    const char *name = JS_ToCString(ctx, argv[1]);
    if (!name) return JS_EXCEPTION;
    GCValue fn = JS_UNDEFINED;
    for (int i = 0; methods[i]; i++) if (!strcmp(name, methods[i])) fn = JS_GetPropertyStr(f->ctx, input, methods[i]);
    JS_FreeCString(ctx, name);
    if (!JS_IsFunction(f->ctx, fn)) return JS_FALSE;
    GCValue args[4];
    int k = 0;
    for (int i = 2; i < argc && k < 4; i++) {
        double d = 0;
        if (JS_ToFloat64(ctx, &d, argv[i])) return JS_EXCEPTION;
        args[k++] = JS_NewFloat64(f->ctx, d);
    }
    if (JS_IsException(JS_Call(f->ctx, fn, input, k, args))) JS_GetException(f->ctx);
    return JS_TRUE;
}

/* window.close() on a popup: closed now; its realm goes at the next turn. */
static GCValue js_frame_close(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    Frame *f = frame_of_realm(ctx);
    if (f && f->popup) {
        f->closing = true;
        JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "closed", JS_TRUE, JS_PROP_CONFIGURABLE);
    }
    return JS_UNDEFINED;
}

/* __cyberTabNavigate(url): the page itself goes there; false in a frame, or
 * with no tab process to do it. */
void (*g_tab_navigate_hook)(const char *url);
/* The page's script has sent it elsewhere: it won't finish loading. */
static bool g_tab_nav_pending;
bool frame_api_nav_pending(void) { return g_tab_nav_pending; }
static GCValue js_tab_navigate(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (!g_tab_navigate_hook || ctx != g_js_context || argc < 1) return JS_FALSE;
    const char *u = JS_ToCString(ctx, argv[0]);
    if (!u) return JS_FALSE;
    g_tab_navigate_hook(u);
    g_tab_nav_pending = true;
    JS_FreeCString(ctx, u);
    return JS_TRUE;
}

/* __cyberTabNavigatePost(url, body ArrayBuffer, type, origin, referer): the page goes there by a form's POST of body;
 * false in a frame, or with no tab process to do it. */
void (*g_tab_navigate_post_hook)(const char *url, const char *type, const char *origin, const char *ref,
                                 const uint8_t *body, size_t body_len);
static GCValue js_tab_navigate_post(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (!g_tab_navigate_post_hook || ctx != g_js_context || argc < 5) return JS_FALSE;
    size_t n = 0;
    uint8_t *b = JS_GetArrayBuffer(ctx, &n, argv[1]);
    if (!b && n) return JS_FALSE;
    const char *u = JS_ToCString(ctx, argv[0]), *ty = JS_ToCString(ctx, argv[2]), *o = JS_ToCString(ctx, argv[3]),
               *r = JS_ToCString(ctx, argv[4]);
    bool ok = u && ty && o && r;
    if (ok) {
        g_tab_navigate_post_hook(u, ty, o, r, b, n);
        g_tab_nav_pending = true;
    }
    if (u) JS_FreeCString(ctx, u);
    if (ty) JS_FreeCString(ctx, ty);
    if (o) JS_FreeCString(ctx, o);
    if (r) JS_FreeCString(ctx, r);
    return JS_NewBool(ctx, ok);
}

/* __cyberWindowById(id): that frame's window as this realm sees it now. */
static GCValue js_window_by_id(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)ctx;
    int32_t id = 0;
    if (argc > 0) JS_ToInt32(ctx, &id, argv[0]);
    /* (as its parent would: the realm asking is one its frame has left) */
    Frame *f = id ? frame_of_window((uint32_t)id) : NULL;
    return f && SAFE_VALID(f->parent) ? window_seen_from(f->parent, (uint32_t)id) : JS_NULL;
}

/* __cyberFrameTraverse(delta): back or forward to another document, if this
 * window's frame has one there; the event loop runs it. */
static GCValue js_frame_traverse(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    int32_t delta = 0;
    if (argc > 0) JS_ToInt32(ctx, &delta, argv[0]);
    /* (the frame whose global it is called on: another window's history, an opener's win.history.back(), is that window's) */
    Frame *f = NULL;
    if (JS_IsObject(this_val))
        for (Frame *q = g_frames; q && !f; q = q->next)
            if (SAFE_VALID(q->ctx) && GC_VALUE_GET_HANDLE(JS_GetGlobalObject(q->ctx)) == GC_VALUE_GET_HANDLE(this_val)) f = q;
    if (!f) f = frame_of_realm(ctx);
    if (!f || !f->hist || !delta) return JS_FALSE;
    int to = f->hist_i + delta;
    if (to < 0 || to >= f->hist_n) return JS_FALSE;
    snprintf(f->url, sizeof f->url, "%s", f->hist[to].url);
    f->traverse = delta;
    f->state = FRAME_PENDING;
    timer_anim_wake(SAFE_VALID(f->ctx) ? f->ctx : ctx);
    return JS_TRUE;
}

/* __cyberFrameHist(): this window's frame's documents, { index, list: [{ url, key, id }] }; null for the page's */
static GCValue js_frame_hist(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    Frame *f = frame_of_realm(ctx);
    if (!f || !f->hist || f->hist_n < 1 || f->popup) return JS_NULL;
    GCValue o = JS_NewObject(ctx), l = JS_NewArray(ctx);
    for (int i = 0; i < f->hist_n; i++) {
        GCValue e = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, e, "url", JS_NewString(ctx, f->hist[i].url));
        JS_SetPropertyStr(ctx, e, "key", JS_NewString(ctx, f->hist[i].key));
        JS_SetPropertyStr(ctx, e, "id", JS_NewString(ctx, f->hist[i].id));
        JS_SetPropertyUint32(ctx, l, (uint32_t)i, e);
    }
    JS_SetPropertyStr(ctx, o, "index", JS_NewInt32(ctx, f->hist_i));
    JS_SetPropertyStr(ctx, o, "list", l);
    return o;
}
/* __cyberFrameHistSet(url, key, id, prune): this document's current entry; prune: no documents after it any more */
static GCValue js_frame_hist_set(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    Frame *f = frame_of_realm(ctx);
    if (!f || !f->hist || f->hist_i >= f->hist_n || argc < 3) return JS_UNDEFINED;
    FrameDoc *d = &f->hist[f->hist_i];
    const char *u = JS_ToCString(ctx, argv[0]), *k = JS_ToCString(ctx, argv[1]), *i = JS_ToCString(ctx, argv[2]);
    if (u) snprintf(d->url, sizeof d->url, "%s", u);
    if (k) snprintf(d->key, sizeof d->key, "%s", k);
    if (i) snprintf(d->id, sizeof d->id, "%s", i);
    if (u) JS_FreeCString(ctx, u);
    if (k) JS_FreeCString(ctx, k);
    if (i) JS_FreeCString(ctx, i);
    if (argc > 3 && JS_ToBool(ctx, argv[3]) > 0) {
        for (int j = f->hist_i + 1; j < f->hist_n; j++) frame_doc_drop(&f->hist[j]);
        f->hist_n = f->hist_i + 1;
    }
    return JS_UNDEFINED;
}

/* __cyberSharedHub(): one object for the page and all its frames and popups (BroadcastChannel's registry), on the page's global */
static GCValue js_shared_hub(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    JSContextHandle m = SAFE_VALID(g_js_context) ? g_js_context : ctx;
    GCValue g = JS_GetGlobalObject(m);
    GCValue h = JS_GetPropertyStr(m, g, "__cyberSharedHubObj");
    if (!JS_IsObject(h)) {
        h = JS_NewObject(m);
        JS_DefinePropertyValueStr(m, g, "__cyberSharedHubObj", h, JS_PROP_CONFIGURABLE);
    }
    return h;
}

/* __cyberFrameAllow(feature): the allowlist this realm's frame element's allow attribute gives the
 * feature ("'none'", "*", ...), or null; __cyberFrameChainHidden(): whether this frame, or one it is
 * in, is not rendered (no box, visibility hidden, or no area), across origins */
static GCValue js_frame_allow(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    Frame *f = frame_of_realm(ctx);
    if (!f || f->popup || !dom_valid(f->iframe) || argc < 1) return JS_NULL;
    const char *al = dom_get_attr_str(f->iframe, "allow");
    const char *feat = JS_ToCString(ctx, argv[0]);
    if (!feat) return JS_NULL;
    if (!al) al = "";
    size_t fl = strlen(feat);
    for (const char *p = al; *p; ) {
        while (*p == ' ' || *p == ';' || *p == '\t' || *p == '\n') p++;
        const char *e = p;
        while (*e && *e != ';') e++;
        if ((size_t)(e - p) >= fl && !strncasecmp(p, feat, fl) && (p[fl] == ' ' || p[fl] == '\t' || p + fl == e)) {
            const char *v = p + fl;
            while (v < e && (*v == ' ' || *v == '\t')) v++;
            const char *ve = e;
            while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) ve--;
            return JS_NewStringLen(ctx, v, (size_t)(ve - v));
        }
        p = *e ? e + 1 : e;
    }
    /* (allowfullscreen: as allow="fullscreen *", HTML 4.8.5) */
    if (!strcasecmp(feat, "fullscreen") && dom_get_attr_str(f->iframe, "allowfullscreen")) return JS_NewString(ctx, "*");
    return JS_NULL;
}
static GCValue js_frame_chain_hidden(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    static const char probe[] =
        "(function (el) { if (!el || !el.isConnected) return true; var cs = el.ownerDocument.defaultView.getComputedStyle(el);"
        " if (cs.display === 'none' || cs.visibility === 'hidden' || cs.visibility === 'collapse') return true;"
        " var r = el.getBoundingClientRect(); return !(r.width > 0 && r.height > 0) || el.clientWidth === 0 || el.clientHeight === 0; })";
    for (Frame *f = frame_of_realm(ctx); f && !f->popup; ) {
        if (!SAFE_VALID(f->parent) || !dom_valid(f->iframe)) return JS_FALSE;
        GCValue fn = JS_Eval(f->parent, probe, sizeof probe - 1, "<frame_hidden>", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsFunction(f->parent, fn)) {
            GCValue el = dom_js(f->parent, f->iframe);
            GCValue r = JS_Call(f->parent, fn, JS_UNDEFINED, 1, &el);
            if (JS_IsException(r)) JS_GetException(f->parent);
            else if (JS_ToBool(f->parent, r) > 0) return JS_TRUE;
        } else JS_GetException(f->parent);
        f = frame_of_realm(f->parent);
    }
    return JS_FALSE;
}

/* __cyberAncestorOrigins(): the origins of the documents this frame is nested in, nearest first, whatever their
 * origin (location.ancestorOrigins, a secure context's ancestors) */
static GCValue js_ancestor_origins(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    GCValue arr = JS_NewArray(ctx);
    uint32_t n = 0;
    for (Frame *f = frame_of_realm(ctx); f && !f->popup && SAFE_VALID(f->parent) && n < 64; f = frame_of_realm(f->parent)) {
        char *o = realm_opaque(f->parent) ? strdup("null") : realm_origin(f->parent);
        JS_SetPropertyUint32(ctx, arr, n++, JS_NewString(ctx, o ? o : "null"));
        free(o);
    }
    return arr;
}

/* __cyberParentPolicy(): the parent document's permissions policy as its own realm computed it (permissions_policy.js),
 * JSON {origin, inherited, declared}; null for none (a top-level document, a popup) */
static GCValue js_parent_policy(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    Frame *f = frame_of_realm(ctx);
    if (!f || f->popup || !SAFE_VALID(f->parent)) return JS_NULL;
    static const char src[] =
        "(function () { try { var p = __cyberPPDoc(document); return JSON.stringify({ origin: p.origin, inherited: p.inherited, declared: p.declared }); }"
        " catch (e) { return null; } })()";
    GCValue r = JS_Eval(f->parent, src, sizeof src - 1, "<parent_policy>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(r)) { JS_GetException(f->parent); return JS_NULL; }
    if (!JS_IsString(r)) return JS_NULL;
    size_t n = 0;
    const char *c = JS_ToCStringLen(f->parent, &n, r);
    if (!c) { JS_GetException(f->parent); return JS_NULL; }
    GCValue out = JS_NewStringLen(ctx, c, n);
    JS_FreeCString(f->parent, c);
    return out;
}

/* __cyberParentCsp(): the parent document's CSP list as its realm holds it (csp.js serialize), for a local-scheme
 * document with an opaque origin, which cannot reach it; null for none */
static GCValue js_parent_csp(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    Frame *f = frame_of_realm(ctx);
    if (!f || f->popup || !SAFE_VALID(f->parent)) return JS_NULL;
    static const char src[] = "(function () { try { return __cyberCsp.serialize(); } catch (e) { return null; } })()";
    GCValue r = JS_Eval(f->parent, src, sizeof src - 1, "<parent_csp>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(r)) { JS_GetException(f->parent); return JS_NULL; }
    if (!JS_IsString(r)) return JS_NULL;
    size_t n = 0;
    const char *c = JS_ToCStringLen(f->parent, &n, r);
    if (!c) { JS_GetException(f->parent); return JS_NULL; }
    GCValue out = JS_NewStringLen(ctx, c, n);
    JS_FreeCString(f->parent, c);
    return out;
}

/* __cyberPrefetch(url, referrerNote "|policy|referrer"): a speculation rule's prefetch, fetched now with
 * Sec-Purpose: prefetch and kept for the next navigation to it; true when it was */
static GCValue js_prefetch(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 1) return JS_FALSE;
    const char *u = JS_ToCString(ctx, argv[0]);
    if (!u) { JS_GetException(ctx); return JS_FALSE; }
    const char *note = argc > 1 && JS_IsString(argv[1]) ? JS_ToCString(ctx, argv[1]) : NULL;
    char key[2048];
    snprintf(key, sizeof key, "%s", u);
    char *h = strchr(key, '#');
    if (h) *h = 0;
    bool ok = false;
    if (prefetched_for(key)) ok = true;
    else {
        char *origin = realm_origin(ctx);
        HttpRequestContext was;
        http_request_context_get(&was);
        http_request_context_set(HTTP_MODE_FRAME, origin);
        free(origin);
        if (note && note[0]) http_note_url_destination(key, note);
        extern void http_next_extra_header(const char *h);
        /* (its rules' tags, Sec-Speculation-Tags, a structured list made by platform_api.js) */
        const char *tags_ = argc > 2 && JS_IsString(argv[2]) ? JS_ToCString(ctx, argv[2]) : NULL;
        char xh_[1100];
        if (tags_ && tags_[0] && !strpbrk(tags_, "\r\n")) snprintf(xh_, sizeof xh_, "Sec-Purpose: prefetch\r\nSec-Speculation-Tags: %s", tags_);
        else snprintf(xh_, sizeof xh_, "Sec-Purpose: prefetch");
        if (tags_) JS_FreeCString(ctx, tags_);
        http_next_extra_header(xh_);
        HttpBuffer buf = {0};
        char err[256] = {0};
        ok = http_get_to_memory(key, &buf, err, sizeof err) && buf.data;
        /* (only a 2xx response is kept, Speculation Rules "prefetch" step: anything else not used) */
        if (ok) { int st_ = 0; if (buf.headers && !strncmp(buf.headers, "HTTP/", 5)) { const char *sp_ = strchr(buf.headers, ' '); if (sp_) st_ = atoi(sp_ + 1); } if (st_ && (st_ < 200 || st_ > 299)) ok = false; }
        http_request_context_set(was.mode, was.initiator);
        if (ok) {
            Prefetched *p = &g_prefetched[g_prefetched_next];
            g_prefetched_next = (g_prefetched_next + 1) % 16;
            if (p->full) http_free_buffer(&p->buf);
            snprintf(p->url, sizeof p->url, "%s", key);
            snprintf(p->final_url, sizeof p->final_url, "%s", http_last_url()[0] ? http_last_url() : key);
            p->buf = buf;
            p->full = true;
        } else http_free_buffer(&buf);
    }
    JS_FreeCString(ctx, u);
    if (note) JS_FreeCString(ctx, note);
    return ok ? JS_TRUE : JS_FALSE;
}

/* __cyberFramePost(url, body ArrayBuffer, contentType): this realm's frame navigates to url with a POST of body (a form
 * submission into it); false when this realm is no frame's */
static GCValue js_frame_post(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    Frame *f = frame_of_realm(ctx);
    if (!f || argc < 3 || f->closing) return JS_FALSE;
    const char *u = JS_ToCString(ctx, argv[0]);
    if (!u) { JS_GetException(ctx); return JS_FALSE; }
    size_t n = 0;
    uint8_t *b = JS_GetArrayBuffer(ctx, &n, argv[1]);
    if (!b) { JS_GetException(ctx); n = 0; }
    const char *t = JS_ToCString(ctx, argv[2]);
    snprintf(f->url, sizeof(f->url), "%s", u);
    frame_referrer_from(f, ctx);
    f->post_body = (uint8_t *)malloc(n + 1);
    if (f->post_body) { if (n) memcpy(f->post_body, b, n); f->post_len = n; }
    snprintf(f->post_type, sizeof f->post_type, "%s", t ? t : "");
    {
        char *o_ = realm_origin(ctx);
        snprintf(f->post_origin, sizeof f->post_origin, "%s", o_ && o_[0] ? o_ : "null");
        free(o_);
    }
    f->state = FRAME_PENDING;
    JS_FreeCString(ctx, u);
    if (t) JS_FreeCString(ctx, t);
    return JS_TRUE;
}

/* __cyberDomain(): this realm's document.domain as set, or null; __cyberDomain(v): set it */
static GCValue js_cyber_domain(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (argc < 1) {
        const char *d = realm_domain(ctx);
        return d ? JS_NewString(ctx, d) : JS_NULL;
    }
    const char *v = JS_ToCString(ctx, argv[0]);
    if (!v) return JS_UNDEFINED;
    if (ctx == g_js_context) { snprintf(g_page_domain, sizeof g_page_domain, "%s", v); g_page_domain_doc = g_main_doc; }
    else {
        Frame *f = frame_of_realm(ctx);
        if (f) { snprintf(f->domain, sizeof f->domain, "%s", v); f->domain_doc = f->doc; }
    }
    return JS_UNDEFINED;
}

/* __cyberReferrerPolicy(): the Referrer-Policy header of this realm's document ("" none) */
static GCValue js_referrer_policy(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    Frame *f = frame_of_realm(ctx);
    return JS_NewString(ctx, f ? f->refpol : g_page_refpol);
}
/* __cyberCspHeaders(): [Content-Security-Policy, Content-Security-Policy-Report-Only] of this realm's document (csp.js) */
/* __cyberPPHeader(): this realm's document's Permissions-Policy header */
static GCValue js_pp_header(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    Frame *f = frame_of_realm(ctx);
    return JS_NewString(ctx, f ? f->pp : g_page_pp);
}
/* __cyberFaceDefine(name): a form-associated custom element's name defined (dom_api.c dom_face_define) */
static GCValue js_face_define(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    extern void dom_face_define(const char *name);
    const char *n = argc > 0 ? JS_ToCString(ctx, argv[0]) : NULL;
    if (n) { dom_face_define(n); JS_FreeCString(ctx, n); }
    return JS_UNDEFINED;
}
/* __cyberREHeader(): this realm's document's Reporting-Endpoints header (reporting.js) */
static GCValue js_re_header(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    Frame *f = frame_of_realm(ctx);
    return JS_NewString(ctx, f ? f->re : g_page_re);
}
/* __cyberSTHeader(): this realm's document's Server-Timing header (platform_api.js) */
static GCValue js_st_header(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    Frame *f = frame_of_realm(ctx);
    return JS_NewString(ctx, f ? f->st : g_page_st);
}
/* __cyberPPROHeader(): this realm's document's Permissions-Policy-Report-Only header (permissions_policy.js) */
static GCValue js_ppro_header(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    Frame *f = frame_of_realm(ctx);
    return JS_NewString(ctx, f ? f->ppro : g_page_ppro);
}
/* __cyberCalHeader(): this realm's document's Connection-Allowlist header (csp.js) */
static GCValue js_cal_header(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    Frame *f = frame_of_realm(ctx);
    return JS_NewString(ctx, f ? f->cal : g_page_cal);
}
static GCValue js_csp_headers(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    Frame *f = frame_of_realm(ctx);
    GCValue a = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, a, 0, JS_NewString(ctx, f ? f->csp[0] : g_page_csp[0]));
    JS_SetPropertyUint32(ctx, a, 1, JS_NewString(ctx, f ? f->csp[1] : g_page_csp[1]));
    return a;
}
/* __cyberCOI(): this realm's document is cross-origin isolated: the top-level document's COOP same-origin with
 * COEP, and each frame's document COEP too (HTML 7.1.3.6, "cross-origin isolation mode") */
static GCValue js_coi(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    if (strcmp(g_page_coop, "same-origin") || !g_page_coep) return JS_FALSE;
    Frame *f = frame_of_realm(ctx);
    if (f && f->popup) return JS_NewBool(ctx, !strcmp(f->coop, "same-origin") && f->coep);
    return JS_NewBool(ctx, !f || f->coep);
}
void frame_api_install(JSContextHandle ctx, GCValue global) {
    JS_DefinePropertyValueStr(ctx, global, "__cyberCOI", JS_NewCFunction(ctx, js_coi, "__cyberCOI", 0), JS_PROP_CONFIGURABLE);
    extern GCValue js_meta_pending(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv);
    JS_DefinePropertyValueStr(ctx, global, "__cyberMetaPending", JS_NewCFunction(ctx, js_meta_pending, "__cyberMetaPending", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberCspHeaders", JS_NewCFunction(ctx, js_csp_headers, "__cyberCspHeaders", 0), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberCalHeader", JS_NewCFunction(ctx, js_cal_header, "__cyberCalHeader", 0), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberFaceDefine", JS_NewCFunction(ctx, js_face_define, "__cyberFaceDefine", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberPPHeader", JS_NewCFunction(ctx, js_pp_header, "__cyberPPHeader", 0), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberREHeader", JS_NewCFunction(ctx, js_re_header, "__cyberREHeader", 0), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberSTHeader", JS_NewCFunction(ctx, js_st_header, "__cyberSTHeader", 0), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberPPROHeader", JS_NewCFunction(ctx, js_ppro_header, "__cyberPPROHeader", 0), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberSwNavDone", JS_NewCFunction(ctx, js_sw_nav_done, "__cyberSwNavDone", 4), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberReferrerPolicy", JS_NewCFunction(ctx, js_referrer_policy, "__cyberReferrerPolicy", 0), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberDomain", JS_NewCFunction(ctx, js_cyber_domain, "__cyberDomain", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberStopFrames", JS_NewCFunction(ctx, js_stop_frames, "__cyberStopFrames", 0), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberFrameAllow", JS_NewCFunction(ctx, js_frame_allow, "__cyberFrameAllow", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberFrameChainHidden", JS_NewCFunction(ctx, js_frame_chain_hidden, "__cyberFrameChainHidden", 0), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberAncestorOrigins", JS_NewCFunction(ctx, js_ancestor_origins, "__cyberAncestorOrigins", 0), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberParentPolicy", JS_NewCFunction(ctx, js_parent_policy, "__cyberParentPolicy", 0), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberParentCsp", JS_NewCFunction(ctx, js_parent_csp, "__cyberParentCsp", 0), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberPrefetch", JS_NewCFunction(ctx, js_prefetch, "__cyberPrefetch", 2), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberFramePost", JS_NewCFunction(ctx, js_frame_post, "__cyberFramePost", 3), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberSharedHub", JS_NewCFunction(ctx, js_shared_hub, "__cyberSharedHub", 0), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberTabNavigate", JS_NewCFunction(ctx, js_tab_navigate, "__cyberTabNavigate", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberTabNavigatePost", JS_NewCFunction(ctx, js_tab_navigate_post, "__cyberTabNavigatePost", 5), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberWindowById", JS_NewCFunction(ctx, js_window_by_id, "__cyberWindowById", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberFrameTraverse", JS_NewCFunction(ctx, js_frame_traverse, "__cyberFrameTraverse", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberFrameHist", JS_NewCFunction(ctx, js_frame_hist, "__cyberFrameHist", 0), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberFrameHistSet", JS_NewCFunction(ctx, js_frame_hist_set, "__cyberFrameHistSet", 4), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberFrameClose", JS_NewCFunction(ctx, js_frame_close, "__cyberFrameClose", 0), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberRemotePost", JS_NewCFunction(ctx, js_remote_post, "__cyberRemotePost", 4), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberRemoteClose", JS_NewCFunction(ctx, js_remote_close, "__cyberRemoteClose", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberHasOpener", JS_NewCFunction(ctx, js_has_opener, "__cyberHasOpener", 0), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberFrameNavigate", JS_NewCFunction(ctx, js_frame_navigate_to, "__cyberFrameNavigate", 1), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "__cyberInputInto", JS_NewCFunction(ctx, js_input_into, "__cyberInputInto", 6), JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, global, "open", JS_NewCFunction(ctx, js_window_open, "open", 0),
                              JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    if (!g_main_doc) g_main_doc = g_dom_document;
    if (g_dom_document == g_main_doc && dom_valid(g_main_doc)) g_dom.realm[dom_slot(g_main_doc)] = dom_realm_index(ctx);
    dom_wrap_set_realm_resolver(realm_of_document);
    JS_DefinePropertyValueStr(ctx, global, "__cyberInactive", JS_NewCFunction(ctx, js_inactive, "__cyberInactive", 2),
                              JS_PROP_CONFIGURABLE);
    anim_api_init();
    static const struct { const char *name; JSCFunction *get; } getters[] = {
        { "contentWindow", js_iframe_get_content_window },
        { "contentDocument", js_iframe_get_content_document },
    };
    /* (<frame> has them too) */
    GCValue fctor = JS_GetPropertyStr(ctx, global, "HTMLFrameElement");
    GCValue fproto = JS_IsObject(fctor) ? JS_GetPropertyStr(ctx, fctor, "prototype") : JS_UNDEFINED;
    /* (and <object>, a document of its own when its data is one) */
    GCValue octor = JS_GetPropertyStr(ctx, global, "HTMLObjectElement");
    GCValue oproto = JS_IsObject(octor) ? JS_GetPropertyStr(ctx, octor, "prototype") : JS_UNDEFINED;
    GCValue ctor = JS_GetPropertyStr(ctx, global, "HTMLIFrameElement");
    GCValue proto = JS_IsObject(ctor) ? JS_GetPropertyStr(ctx, ctor, "prototype") : JS_UNDEFINED;
    if (!JS_IsObject(proto)) return;
    for (size_t i = 0; i < sizeof(getters) / sizeof(getters[0]); i++) {
        JSAtom a = JS_NewAtom(ctx, getters[i].name);
        JS_DefinePropertyGetSet(ctx, proto, a, JS_NewCFunction(ctx, getters[i].get, getters[i].name, 0),
                                JS_UNDEFINED, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
        if (JS_IsObject(fproto))
            JS_DefinePropertyGetSet(ctx, fproto, a, JS_NewCFunction(ctx, getters[i].get, getters[i].name, 0),
                                    JS_UNDEFINED, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
        if (JS_IsObject(oproto))
            JS_DefinePropertyGetSet(ctx, oproto, a, JS_NewCFunction(ctx, getters[i].get, getters[i].name, 0),
                                    JS_UNDEFINED, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
        JS_FreeAtom(ctx, a);
    }
    JSAtom src = JS_NewAtom(ctx, "src");
    JS_DefinePropertyGetSet(ctx, proto, src, JS_NewCFunction(ctx, js_iframe_get_src, "get src", 0),
                            JS_NewCFunction(ctx, js_iframe_set_src, "set src", 1),
                            JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, src);
    JSAtom srcdoc = JS_NewAtom(ctx, "srcdoc");
    JS_DefinePropertyGetSet(ctx, proto, srcdoc, JS_NewCFunction(ctx, js_iframe_get_srcdoc, "get srcdoc", 0),
                            JS_NewCFunction(ctx, js_iframe_set_srcdoc, "set srcdoc", 1),
                            JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, srcdoc);
}

/* The base URL an about:blank or about:srcdoc frame falls back on: its
 * parent's document's (HTML "fallback base URL"); NULL when not one. */
char *frame_api_fallback_base(JSContextHandle ctx) {
    Frame *f = frame_of_realm(ctx);
    return f && f->fallback_base[0] ? strdup(f->fallback_base) : NULL;
}
