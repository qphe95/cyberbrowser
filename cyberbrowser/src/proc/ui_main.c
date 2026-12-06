/* ui_main.c - cb_ui.exe: the UI process (SANDBOX_DESIGN.md sections 2.2, 7.4).
 *
 * Started by the coordinator with its channel (and start URLs, hex):
 *   cb_ui.exe --chan S E0 E1 [HEX ...]
 * It gets its channel to the GPU process from the coordinator (CU_GPU), and
 * again if that restarts.
 *
 * Owns the windows: each has a tab strip, an address bar and a content area,
 * and the tab table says which tabs each window has and which is active
 * (each tab's URL and title too).  A window's content area is a child window
 * the GPU process presents its active tab's frames into (UG_WINDOW); until it
 * has (GU_SHOWN), it stays hidden and the UI shows "Loading..." or what went
 * wrong.  The UI sends the active tab the user's input.  Following a link or
 * typing a URL replaces the tab's process with a new one.  What a tab sends
 * is read by ui_core.c (proved); a tab opens a new tab only for a click the
 * user gave it.
 *
 * Dragging a tab moves it: along its strip, onto another window's strip, or
 * out of every strip into a window of its own.  The tab's process doesn't
 * notice beyond a new size: the GPU process presents the content it already
 * has in the other window.  Scrolling goes to the tab and to the GPU process
 * at once, which moves the content it has before the tab draws again.
 *
 * Keys: Ctrl+T new tab, Ctrl+N new window, Ctrl+W close tab, Ctrl+L address
 * bar, Ctrl+Tab next tab, Page Up/Down, arrows and Space scroll.
 *
 * CYBER_UI_SCRIPT=<file>: run commands from a file, one per line, for tests:
 *   open URL | go URL | waitload [MS [QUIET]] (logs the load's timing) | wait MS | click X Y | scroll DY |
 *   smoothwheel X Y DY (a wheel notch's scroll, spread out as the mouse wheel's is) |
 *   select I | close | resize W H | shot FILE.bmp | log TEXT | quit |
 *   detach (the active tab into a new window) | attach W (into window W) |
 *   dragout | dragto W (the same, dragged with the mouse handlers) |
 *   window W (later commands act on window W) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <windowsx.h>
#include <mmsystem.h>
#include <math.h>
#include "scroll_curve.h"

#include "chan.h"
#include "bigmsg.h"
#include "proto.h"
#include "spawn.h"
#include "ui_core.h"
#include "site.h"

#define MAX_TABS 60
#define MAX_WINS 8
#define STRIP_H 34
#define ADDR_H 34
#define CONTENT_Y (STRIP_H + ADDR_H)
#define TAB_MAX_W 220
#define NEW_TAB_W 34
#define DRAG_START 8            /* px the mouse moves before a press on a tab becomes a drag */

enum { ST_STARTING, ST_LOADING, ST_LOADED, ST_FAILED, ST_CRASHED };

typedef struct Tab {
    bool used;
    int win;                    /* the window it is in */
    uint32_t id;                /* of its current process */
    char url[PROTO_URL_MAX + 1];
    char site[SITE_MAX];        /* the site its current process is for ("": none) */
    char title[PROTO_TITLE_MAX + 1];
    int state;
    bool started;               /* channel attached */
    Chan chan;                  /* side 0: the UI */
    bool has_frame;             /* it sent one to the GPU process */
    bool nav_wait;              /* (a navigation in its process: frames are the old page's
                                 * until it says it loads the new one) */
    bool shown;                 /* the GPU process presented one in its window */
    uint32_t scroll_seq;
    TuScrollBoxes scroll_boxes;
    TuFrame frame;
    DWORD last_frame_tick;
    double start_ms, frame_ms, loaded_ms, last_frame_ms;  /* load timing for scripts: process started, first and last frames, loaded */
    unsigned frames;
    bool vis_told, visible;     /* what its process was last told (UT_VISIBLE) */
    UiGesture gesture;          /* its process's last click, for opening a tab */
    int reuses;   /* (pages its process has loaded since it started) */
    bool spare;   /* (g_spare: a process for its site's next page, in no window) */
    /* Paint holding: the process of the page it left, kept until this one's
     * first frame is shown, its last frame on the screen meanwhile (0: none). */
    uint32_t hold_id;
    double hold_ms;
    double bar;   /* (the loading bar: how far along, 0 to 1, never back) */
    /* Smooth scrolling (scroll_curve.h): the curve it is on, in the running sum
     * of its smooth scrolls (sc_sent: how much of that the tab has been sent);
     * a box's (sc_box: over a scroller of the page's, the tab's alone to move)
     * or the viewport's, which the GPU process follows; where the wheel was.
     * sc_ring: the sum after each step, by its scroll_seq, for where a frame
     * was along it. */
    ScrollCurve sc;
    bool sc_on, sc_box;
    int sc_x, sc_y;
    int64_t sc_sent;
    double sc_step_at;
    struct { uint32_t seq; int64_t cum; } sc_ring[64];
    uint32_t sc_rn;
} Tab;

typedef struct Win {
    bool used;
    HWND wnd, addr, content;
    int cw, ch;                 /* client size */
    int order[MAX_TABS];        /* its tabs (indices into g_tabs), left to right */
    int n, active;              /* active: index into order, -1 none */
    UgWindow told;              /* what the GPU process was last told */
    uint64_t chrome;            /* what its strip, title and address bar last showed (chrome_key) */
    bool pressed;               /* a button went down on the content: its moves and release are the page's */
    int last_mx, last_my;       /* (the last move sent) */
} Win;

static Chan g_coord;            /* side 1: the UI */
static Tab g_tabs[MAX_TABS];
static Win g_wins[MAX_WINS];
static int g_focus;             /* the window script commands act on */
static uint32_t g_next_id = 1;
static Chan g_gpu;              /* side 0: the UI */
static bool g_have_gpu, g_gpu_before;
static BigRx g_gpu_rx;
static WNDPROC g_addr_proc;
static HFONT g_font;
static bool g_quitting;

static void ui_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

static int content_w(const Win *w) { int v = w->cw; return v < 1 ? 1 : v > SURFACE_MAX_W ? SURFACE_MAX_W : v; }
static int content_h(const Win *w) {
    int v = w->ch - CONTENT_Y;
    return v < 1 ? 1 : v > SURFACE_MAX_H ? SURFACE_MAX_H : v;
}

static wchar_t *wide(const char *s, wchar_t *buf, int cap) {
    if (!MultiByteToWideChar(CP_UTF8, 0, s, -1, buf, cap)) buf[0] = 0;
    buf[cap - 1] = 0;
    return buf;
}

static int win_of_hwnd(HWND h) {
    for (int i = 0; i < MAX_WINS; i++)
        if (g_wins[i].used && (g_wins[i].wnd == h || g_wins[i].addr == h || g_wins[i].content == h)) return i;
    return -1;
}

static Tab *active_tab(const Win *w) {
    return w->active >= 0 && w->active < w->n ? &g_tabs[w->order[w->active]] : NULL;
}

/* Each tab's process told whether it is shown (its window's active tab, the
 * window not minimized): a hidden one does not render. */
static void tell_visibility(void) {
    for (int i = 0; i < MAX_TABS; i++) {
        Tab *t = &g_tabs[i];
        if (!t->used || !t->started || !g_wins[t->win].used) continue;
        bool v = active_tab(&g_wins[t->win]) == t && !IsIconic(g_wins[t->win].wnd);
        if (t->vis_told && t->visible == v) continue;
        UtVisible m = { v ? 1u : 0u };
        if (chan_send(&t->chan, UT_VISIBLE, &m, sizeof(m), 100)) { t->vis_told = true; t->visible = v; }
    }
}

/* ---- tabs ---------------------------------------------------------------- */

static void release(Tab *t) {
    if (t->started) chan_close(&t->chan);
    t->started = false;
    t->has_frame = false;
    t->shown = false;
}

/* Tell the GPU process what window w's content window shows (its active tab
 * once that has a frame), and show the content window once that's presented. */
static void show_content(Win *w) {
    if (!w->used) return;
    Tab *t = active_tab(w);
    UgWindow u = { (uint64_t)(uintptr_t)w->content, t && t->started && t->has_frame ? t->id : 0,
                   (uint32_t)content_w(w), (uint32_t)content_h(w) };
    /* (paint holding: until the new page's first frame is shown, the page
     * it left, still in its window, as Chrome keeps the old page up rather
     * than show a blank one) */
    bool held = t && t->hold_id && !(u.tab && t->shown);
    if (held && !u.tab) u.tab = t->hold_id;
    if (g_have_gpu && memcmp(&u, &w->told, sizeof(u)) != 0 &&
        big_send(&g_gpu, UG_WINDOW, &u, sizeof(u), NULL, 0, NULL, 0, 1000))
        w->told = u;
    bool visible = (u.tab && t->shown) || held;
    if (visible != (IsWindowVisible(w->content) != 0)) ShowWindow(w->content, visible ? SW_SHOWNA : SW_HIDE);
}

/* Milliseconds on the performance counter (load timing). */
static double ui_now_ms(void) {
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

/* The site of url into out (SITE_MAX): false for a URL with none. */
static bool url_site(const char *url, char *out) {
    char scheme[8], host[SITE_HOST_MAX + 1];
    return site_url_host((const uint8_t *)url, (uint32_t)strlen(url), scheme, sizeof(scheme), host, sizeof(host)) &&
           site_of(scheme, host, out);
}

/* A page t goes to starts where it starts, not moved on by the smooth
 * scroll it was in (as Chrome ends a scroll animation at a navigation): the
 * curve stopped where it is.  fresh: another process, the GPU process's
 * another tab too, whose steps and frames number from the start again, so
 * the running sum and the steps' record start over with them. */
static void smooth_curve_to_gpu(Tab *t);
static void smooth_stop(Tab *t, bool fresh) {
    bool was = t->sc_on;
    t->sc_on = false;
    if (fresh) {
        t->sc_sent = 0;
        t->sc_rn = 0;
    }
    t->sc = sc_make(ui_now_ms(), (double)t->sc_sent, (double)t->sc_sent, 0.0);
    t->sc.dur = 0.0;
    if (was && !fresh) smooth_curve_to_gpu(t);
}

/* What a tab's new process starts with: no frames, no title, loading. */
static void tab_fresh(Tab *t) {
    t->bar = 0.0;
    t->start_ms = ui_now_ms();
    t->frame_ms = t->loaded_ms = t->last_frame_ms = 0;
    t->frames = 0;
    t->vis_told = false;
    t->state = ST_STARTING;
    t->has_frame = false;
    t->shown = false;
    t->title[0] = 0;
    t->scroll_seq = 0;
    t->scroll_boxes.n = 0;
    smooth_stop(t, true);
    memset(&t->gesture, 0, sizeof(t->gesture));
}

static void start_process_as(Tab *t, uint16_t kind) {
    static uint8_t msg[sizeof(UcOpenTab) + PROTO_URL_MAX];
    Win *w = &g_wins[t->win];
    if (!url_site(t->url, t->site)) t->site[0] = 0;
    tab_fresh(t);
    t->id = g_next_id++;
    UcOpenTab o = { t->id, (uint32_t)content_w(w), (uint32_t)content_h(w) };
    size_t n = strlen(t->url);
    memcpy(msg, &o, sizeof(o));
    memcpy(msg + sizeof(o), t->url, n);
    chan_send(&g_coord, kind, msg, (uint32_t)(sizeof(o) + n), 1000);
}

static void start_process(Tab *t) { start_process_as(t, UC_OPEN_TAB); }

/* The held page's process ended (its successor's frame is shown, or won't be). */
static void hold_drop(Tab *t) {
    if (!t->hold_id) return;
    UcTab c = { t->hold_id };
    chan_send(&g_coord, UC_CLOSE_TAB, &c, sizeof(c), 1000);
    t->hold_id = 0;
}

static void end_process(Tab *t) {
    hold_drop(t);
    if (t->id) {
        UcTab c = { t->id };
        chan_send(&g_coord, UC_CLOSE_TAB, &c, sizeof(c), 1000);
    }
    release(t);
    t->id = 0;
}

/* t goes to another process: its current one, if its page is on the screen,
 * is held there until the next one's first frame is (hold_drop), else it
 * ends now.  CYBER_PAINT_HOLD=0: always now; and in a test run's UI
 * (CYBER_UI_QUIET), whose shots are of the page it went to. */
static void hold_process(Tab *t) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("CYBER_PAINT_HOLD"); on = !(e && e[0] == '0') && !getenv("CYBER_UI_QUIET"); }
    if (!(on && t->id && t->started && t->shown)) { end_process(t); return; }
    hold_drop(t);
    t->hold_id = t->id;
    t->hold_ms = ui_now_ms();
    release(t);         /* (its channel: nothing more of it is wanted, but its frame) */
    t->id = 0;
}

/* What window w's chrome shows, as one number: its tabs' titles, URLs and
 * states, which is active, and its size. */
static uint64_t chrome_mix(uint64_t h, const void *p, size_t n) {
    for (size_t i = 0; i < n; i++) h = (h ^ ((const uint8_t *)p)[i]) * 1099511628211ull;
    return h;
}
static uint64_t chrome_key(const Win *w) {
    uint64_t h = 1469598103934665603ull;
    h = chrome_mix(h, &w->n, sizeof w->n);
    h = chrome_mix(h, &w->active, sizeof w->active);
    h = chrome_mix(h, &w->cw, sizeof w->cw);
    h = chrome_mix(h, &w->ch, sizeof w->ch);
    bool typing = GetFocus() == w->addr;
    h = chrome_mix(h, &typing, sizeof typing);
    for (int i = 0; i < w->n; i++) {
        const Tab *t = &g_tabs[w->order[i]];
        int st[3] = { t->state, t->started, t->shown };
        h = chrome_mix(h, st, sizeof st);
        h = chrome_mix(h, t->title, strlen(t->title) + 1);
        h = chrome_mix(h, t->url, strlen(t->url) + 1);
    }
    return h ? h : 1;
}

/* CYBER_UI_QUIET: titles, the address and the strip stay as first painted (a
 * test run's six windows, each on a new page 25 times a second, spent a core
 * painting them, and Explorer's taskbar half of one following the titles). */
static bool g_quiet;

static void update_chrome(Win *w) {
    if (!w->used) return;
    /* (unchanged: nothing to set or paint again; a page's load sends several) */
    uint64_t key = chrome_key(w);
    if (key == w->chrome || (g_quiet && w->chrome)) { show_content(w); return; }
    w->chrome = key;
    wchar_t buf[PROTO_URL_MAX + 64];
    Tab *t = active_tab(w);
    if (t) {
        if (GetFocus() != w->addr) SetWindowTextW(w->addr, wide(t->url, buf, PROTO_URL_MAX + 1));
        wchar_t title[PROTO_TITLE_MAX + 1];
        wide(t->title[0] ? t->title : t->url, title, PROTO_TITLE_MAX + 1);
        _snwprintf(buf, PROTO_URL_MAX + 64, L"%ls - CyberBrowser", title);
        buf[PROTO_URL_MAX + 63] = 0;
        SetWindowTextW(w->wnd, buf);
    } else {
        SetWindowTextW(w->addr, L"");
        SetWindowTextW(w->wnd, L"CyberBrowser");
    }
    show_content(w);
    InvalidateRect(w->wnd, NULL, FALSE);
}

static void update_tab(Tab *t) { update_chrome(&g_wins[t->win]); }

/* CYBER_TAB_REUSE=1: a page of the site a tab's process is for loads in
 * that process (UT_NAVIGATE), as a browser's same-site navigations keep
 * their renderer; another site's gets a new one.  (g_reuse, above) */
static int g_reuse_max;   /* (CYBER_TAB_REUSE_MAX: a new process after that many pages; 0 none) */

/* (CYBER_TAB_FRESH: comma-separated pieces of URL whose pages always get a new process: heavy ones a used process may not hold) */
static bool fresh_url(const char *url) {
    const char *l = getenv("CYBER_TAB_FRESH");
    while (l && *l) {
        const char *e = strchr(l, ',');
        size_t n = e ? (size_t)(e - l) : strlen(l);
        if (n) { char piece[256]; if (n >= sizeof piece) n = sizeof piece - 1; memcpy(piece, l, n); piece[n] = 0; if (strstr(url, piece)) return true; }
        l = e ? e + 1 : NULL;
    }
    return false;
}

/* A spare tab process (UC_OPEN_SPARE), as Chrome keeps a spare renderer:
 * started once a page of a site has loaded, for that site, with its engine
 * set up and nothing loaded; a navigation of a tab to a page of that site
 * that would start a process takes it instead, and is spared the ~60 ms of
 * a process's start (its engine ready, its connections open).  One at a
 * time; another site's load replaces it.  CYBER_SPARE=0: none. */
static int g_spare = -1;
static bool spare_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("CYBER_SPARE"); on = !(e && e[0] == '0'); }
    return on;
}

static void spare_drop(void) {
    if (g_spare < 0) return;
    Tab *s = &g_tabs[g_spare];
    end_process(s);
    s->used = false;
    g_spare = -1;
}

static bool g_reuse;
static void spare_make(const Tab *t) {
    if (!spare_on() || g_reuse || !t->site[0] || t->spare) return;
    if (g_spare >= 0) {
        const Tab *s = &g_tabs[g_spare];
        if (s->id && s->state != ST_CRASHED && s->state != ST_FAILED && !strcmp(s->site, t->site)) return;
        spare_drop();
    }
    int ti = -1;
    for (int i = 0; i < MAX_TABS && ti < 0; i++)
        if (!g_tabs[i].used) ti = i;
    if (ti < 0) return;
    Tab *s = &g_tabs[ti];
    memset(s, 0, sizeof(*s));
    s->used = true;
    s->spare = true;
    s->win = t->win;
    snprintf(s->url, sizeof(s->url), "%s", t->url);
    g_spare = ti;
    start_process_as(s, UC_OPEN_SPARE);
}

/* t's next page, url, in the spare's process if that is url's site's and
 * running: t's own process ends, and the spare's is t's from now on. */
static bool fresh_url(const char *url);
static void resize_tab(Tab *t);
static bool spare_take(Tab *t, const char *url) {
    if (g_spare < 0 || &g_tabs[g_spare] == t) return false;
    Tab *s = &g_tabs[g_spare];
    char site[SITE_MAX];
    size_t n = strlen(url);
    if (!s->id || !s->started || s->state == ST_CRASHED || s->state == ST_FAILED || n == 0 || n > PROTO_URL_MAX ||
        !url_site(url, site) || strcmp(site, s->site) != 0 || fresh_url(url))
        return false;
    hold_process(t);
    t->reuses = 0;
    snprintf(t->url, sizeof(t->url), "%s", url);
    memcpy(t->site, s->site, sizeof(t->site));
    tab_fresh(t);
    t->id = s->id;
    t->chan = s->chan;
    t->started = true;
    t->state = ST_LOADING;
    s->used = false;
    s->started = false;
    g_spare = -1;
    resize_tab(t);          /* (its window's size now) */
    tell_visibility();      /* (it was told hidden, in no window) */
    if (!chan_send(&t->chan, UT_NAVIGATE, url, (uint32_t)n, 1000)) return false;
    ui_log("[ui] tab %u takes the spare process for %s", t->id, url);
    return true;
}

static void navigate(Tab *t, const char *url) {
    char site[SITE_MAX];
    size_t n = strlen(url);
    if (getenv("CYBER_REUSE_DEBUG"))
        ui_log("[ui] navigate: reuse %d id %u started %d state %d site %s", g_reuse, t->id, t->started, t->state, t->site);
    if (g_reuse && t->id && t->started && t->state != ST_CRASHED && t->site[0] && n <= PROTO_URL_MAX &&
        !(g_reuse_max > 0 && t->reuses >= g_reuse_max) && !fresh_url(url) &&
        url_site(url, site) && !strcmp(site, t->site) && chan_send(&t->chan, UT_NAVIGATE, url, (uint32_t)n, 1000)) {
        t->reuses++;
        smooth_stop(t, false);
        snprintf(t->url, sizeof(t->url), "%s", url);
        t->start_ms = ui_now_ms();
        t->frame_ms = t->loaded_ms = t->last_frame_ms = 0;
        t->frames = 0;
        t->bar = 0.0;
        t->nav_wait = true;
        t->state = ST_LOADING;
        t->title[0] = 0;
        update_tab(t);
        return;
    }
    if (spare_take(t, url)) { update_tab(t); return; }
    hold_process(t);
    t->reuses = 0;
    snprintf(t->url, sizeof(t->url), "%s", url);
    start_process(t);
    update_tab(t);
}

static int new_tab(void) {
    for (int i = 0; i < MAX_TABS; i++)
        if (!g_tabs[i].used) {
            memset(&g_tabs[i], 0, sizeof(Tab));
            g_tabs[i].used = true;
            return i;
        }
    return -1;
}

/* A tab asked to navigate in its process that hasn't answered: its page is stuck (in a
 * script, in layout) and can't take it.  Another process for the address asked for, and
 * this one ended.  CYBER_NAV_HANG_MS, default 5 s. */
static void restart_hung_tabs(void) {
    static int limit = -1;
    if (limit < 0) { const char *e = getenv("CYBER_NAV_HANG_MS"); limit = e ? atoi(e) : 5000; }
    if (limit <= 0) return;
    double now = ui_now_ms();
    for (int i = 0; i < MAX_TABS; i++) {
        Tab *t = &g_tabs[i];
        if (!t->used || !t->nav_wait || !t->id || now - t->start_ms < limit) continue;
        ui_log("[ui] tab %u did not take a navigation in %d ms: restarted", t->id, limit);
        t->nav_wait = false;
        end_process(t);
        t->reuses = 0;
        start_process(t);
        update_tab(t);
    }
}

/* Put tab ti into window wi at position pos (clamped), active. */
static void insert_tab(int wi, int ti, int pos) {
    Win *w = &g_wins[wi];
    if (pos < 0 || pos > w->n) pos = w->n;
    memmove(&w->order[pos + 1], &w->order[pos], (size_t)(w->n - pos) * sizeof(int));
    w->order[pos] = ti;
    w->n++;
    w->active = pos;
    g_tabs[ti].win = wi;
}

/* Take tab ti out of its window's strip (its process goes on). */
static void remove_tab(int ti) {
    Win *w = &g_wins[g_tabs[ti].win];
    int pos = -1;
    for (int i = 0; i < w->n; i++)
        if (w->order[i] == ti) pos = i;
    if (pos < 0) return;
    memmove(&w->order[pos], &w->order[pos + 1], (size_t)(w->n - pos - 1) * sizeof(int));
    w->n--;
    if (w->active > pos || w->active >= w->n) w->active--;
    if (w->active < 0 && w->n) w->active = 0;
}

static void open_tab_in(int wi, const char *url) {
    int ti = new_tab();
    if (ti < 0 || !g_wins[wi].used) return;
    snprintf(g_tabs[ti].url, sizeof(g_tabs[ti].url), "%s", url);
    insert_tab(wi, ti, g_wins[wi].n);
    start_process(&g_tabs[ti]);
    update_chrome(&g_wins[wi]);
}

static void close_window(int wi);

static void close_tab(int wi, int pos) {
    Win *w = &g_wins[wi];
    if (pos < 0 || pos >= w->n) return;
    int ti = w->order[pos];
    end_process(&g_tabs[ti]);
    remove_tab(ti);
    g_tabs[ti].used = false;
    if (w->n == 0) {
        close_window(wi);
        return;
    }
    update_chrome(w);
}

static Tab *tab_by_id(uint32_t id) {
    for (int i = 0; i < MAX_TABS; i++)
        if (g_tabs[i].used && g_tabs[i].id == id) return &g_tabs[i];
    return NULL;
}

/* Tell tab t its content size (that of its window). */
static void resize_tab(Tab *t) {
    if (!t->started) return;
    Win *w = &g_wins[t->win];
    UtSize s = { (uint32_t)content_w(w), (uint32_t)content_h(w) };
    chan_send(&t->chan, UT_RESIZE, &s, sizeof(s), 100);
}

/* What the user typed: a URL, or a host to put https:// in front of. */
static void typed_url(const char *in, char *out, size_t cap) {
    while (*in == ' ') in++;
    if (!strncmp(in, "http://", 7) || !strncmp(in, "https://", 8) || !strcmp(in, "about:blank"))
        snprintf(out, cap, "%s", in);
    else
        snprintf(out, cap, "https://%s", in);
    size_t n = strlen(out);
    while (n && out[n - 1] == ' ') out[--n] = 0;
}

/* ---- windows -------------------------------------------------------------- */

static LRESULT CALLBACK wnd_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp);
static LRESULT CALLBACK addr_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp);

/* A window's content window (content_proc): hidden until a frame is presented. */
static HWND make_content(Win *w) {
    return CreateWindowW(L"CyberContent", NULL, WS_CHILD | WS_CLIPSIBLINGS, 0, CONTENT_Y, content_w(w),
                         content_h(w), w->wnd, NULL, GetModuleHandleW(NULL), NULL);
}

/* A new window, client size cw x ch, at (x, y) on the screen (CW_USEDEFAULT:
 * where Windows likes).  -1 if there are too many. */
static int new_window(int x, int y, int cw, int ch) {
    int wi = -1;
    for (int i = 0; i < MAX_WINS && wi < 0; i++)
        if (!g_wins[i].used) wi = i;
    if (wi < 0) return -1;
    Win *w = &g_wins[wi];
    memset(w, 0, sizeof(*w));
    w->used = true;
    w->active = -1;
    w->cw = cw;
    w->ch = ch;
    RECT r = { 0, 0, cw, ch };
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HINSTANCE hi = GetModuleHandleW(NULL);
    w->wnd = CreateWindowW(L"CyberBrowser", L"CyberBrowser", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, x, y,
                           r.right - r.left, r.bottom - r.top, NULL, NULL, hi, NULL);
    if (!w->wnd) {
        w->used = false;
        return -1;
    }
    w->content = make_content(w);
    w->addr = CreateWindowW(L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, 10, STRIP_H + 5,
                            cw - 20, ADDR_H - 10, w->wnd, NULL, hi, NULL);
    SendMessageW(w->addr, WM_SETFONT, (WPARAM)g_font, TRUE);
    g_addr_proc = (WNDPROC)SetWindowLongPtrW(w->addr, GWLP_WNDPROC, (LONG_PTR)addr_proc);
    /* Channels keep being read while Windows runs a move or resize loop. */
    SetTimer(w->wnd, 1, 15, NULL);
    ShowWindow(w->wnd, SW_SHOW);
    return wi;
}

/* Window wi goes, with whatever tabs are left in it.  The last one ends the
 * browser. */
static void close_window(int wi) {
    Win *w = &g_wins[wi];
    if (!w->used) return;
    while (w->n) {
        int ti = w->order[w->n - 1];
        end_process(&g_tabs[ti]);
        g_tabs[ti].used = false;
        w->n--;
    }
    UgWindow gone = { (uint64_t)(uintptr_t)w->content, 0, 0, 0 };
    if (g_have_gpu) big_send(&g_gpu, UG_WINDOW, &gone, sizeof(gone), NULL, 0, NULL, 0, 1000);
    w->used = false;
    HWND h = w->wnd;
    w->wnd = NULL;
    DestroyWindow(h);
    for (int i = 0; i < MAX_WINS; i++)
        if (g_wins[i].used) {
            if (g_focus == wi) g_focus = i;
            return;
        }
    if (!g_quitting) {
        g_quitting = true;
        chan_send(&g_coord, UC_QUIT, NULL, 0, 1000);
        PostQuitMessage(0);
    }
}

/* Move tab ti into window wi at pos: its process carries on, the GPU
 * process presents what it has there, and the tab hears its new size. */
static void move_tab(int ti, int wi, int pos) {
    Tab *t = &g_tabs[ti];
    int from = t->win;
    remove_tab(ti);
    insert_tab(wi, ti, pos);
    t->shown = false;
    resize_tab(t);
    ui_log("[ui] tab %u moved to window %d", t->id, wi);
    if (g_wins[from].n == 0 && from != wi) close_window(from);
    else update_chrome(&g_wins[from]);
    update_chrome(&g_wins[wi]);
}

/* Tab ti into a window of its own at screen point (x, y). */
static void detach_tab(int ti, int x, int y) {
    Win *src = &g_wins[g_tabs[ti].win];
    /* Its title bar on the screen the drop was on. */
    MONITORINFO mi;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(MonitorFromPoint((POINT){ x, y }, MONITOR_DEFAULTTONEAREST), &mi)) {
        if (x > mi.rcWork.right - 200) x = mi.rcWork.right - 200;
        if (y > mi.rcWork.bottom - 100) y = mi.rcWork.bottom - 100;
        if (x < mi.rcWork.left) x = mi.rcWork.left;
        if (y < mi.rcWork.top) y = mi.rcWork.top;
    }
    int wi = new_window(x, y, src->cw, src->ch);
    if (wi < 0) return;
    move_tab(ti, wi, 0);
    g_focus = wi;
}

/* ---- messages from the coordinator and the tabs ----------------------------- */

static void from_coord(const ChanMsg *m) {
    switch (m->type) {
    case CU_TAB_STARTED: {
        if (m->len != sizeof(CuTabStarted)) return;
        CuTabStarted s;
        memcpy(&s, m->data, sizeof(s));
        HANDLE hs = (HANDLE)(uintptr_t)s.chan_section, h0 = (HANDLE)(uintptr_t)s.chan_ev0,
               h1 = (HANDLE)(uintptr_t)s.chan_ev1;
        Tab *t = tab_by_id(s.tab);
        if (!t) {
            /* A tab closed (or navigated) since it was asked for: drop its
             * handles and end its process. */
            CloseHandle(hs); CloseHandle(h0); CloseHandle(h1);
            UcTab c = { s.tab };
            chan_send(&g_coord, UC_CLOSE_TAB, &c, sizeof(c), 1000);
            return;
        }
        if (!chan_attach(&t->chan, hs, h0, h1, 0)) { t->state = ST_FAILED; return; }
        t->started = true;
        ui_log("[ui] tab %u started", t->id);
        resize_tab(t);          /* in case its window changed size since it was asked for */
        return;
    }
    case CU_TAB_EXITED: {
        if (m->len != sizeof(CuTabExited)) return;
        CuTabExited x;
        memcpy(&x, m->data, sizeof(x));
        Tab *t = tab_by_id(x.tab);
        if (!t) return;
        ui_log("[ui] tab %u exited with %u", x.tab, x.exit_code);
        hold_drop(t);
        release(t);
        t->id = 0;
        t->state = ST_CRASHED;
        snprintf(t->title, sizeof(t->title), "Crashed (%u)", x.exit_code);
        update_tab(t);
        return;
    }
    case CU_GPU: {
        if (m->len != sizeof(CuGpu)) return;
        CuGpu g;
        memcpy(&g, m->data, sizeof(g));
        if (g_have_gpu) chan_close(&g_gpu);
        big_free(&g_gpu_rx);
        memset(&g_gpu_rx, 0, sizeof(g_gpu_rx));
        g_have_gpu = chan_attach(&g_gpu, (HANDLE)(uintptr_t)g.chan_section, (HANDLE)(uintptr_t)g.chan_ev0,
                                 (HANDLE)(uintptr_t)g.chan_ev1, 0);
        for (int i = 0; i < MAX_TABS; i++) g_tabs[i].shown = false;
        for (int i = 0; i < MAX_WINS; i++) {
            Win *w = &g_wins[i];
            if (!w->used) continue;
            memset(&w->told, 0, sizeof(w->told));
            /* A new GPU process (not the first): new content windows too.
             * The old ones stay tied to the old process's swap chains, and
             * another can't be made on them (VK_ERROR_NATIVE_WINDOW_IN_USE_KHR). */
            if (g_gpu_before) {
                DestroyWindow(w->content);
                w->content = make_content(w);
            }
        }
        g_gpu_before = true;
        ui_log("[ui] %s the GPU process", g_have_gpu ? "connected to" : "could not connect to");
        for (int i = 0; i < MAX_WINS; i++) show_content(&g_wins[i]);
        return;
    }
    case CU_TAB_FAILED: {
        if (m->len != sizeof(UcTab)) return;
        UcTab x;
        memcpy(&x, m->data, sizeof(x));
        Tab *t = tab_by_id(x.tab);
        if (!t) return;
        t->id = 0;
        t->state = ST_FAILED;
        snprintf(t->title, sizeof(t->title), "Could not open");
        update_tab(t);
        return;
    }
    }
}

/* A tab's message, as ui_tab_message (proved) reads it. */
static void from_tab(Tab *t, const ChanMsg *m) {
    static UiTabMsg u;
    switch (ui_tab_message(m->type, m->data, m->len, &u)) {
    case TU_FRAME:
        if (t->nav_wait) return;   /* (the old page's) */
        t->frame = u.frame;
        t->last_frame_tick = GetTickCount();
        t->last_frame_ms = ui_now_ms();
        t->frames++;
        if (!t->frame_ms) t->frame_ms = t->last_frame_ms;
        if (!t->has_frame) {
            t->has_frame = true;
            show_content(&g_wins[t->win]);
        }
        return;
    case TU_SCROLL_BOXES:
        t->scroll_boxes = u.boxes;
        return;
    case TU_TITLE:
        memcpy(t->title, u.text, u.text_len + 1);
        update_tab(t);
        return;
    case TU_STATE:
        if (t->spare) return;   /* (loading nothing: its engine starting) */
        t->nav_wait = false;
        t->state = u.state == TAB_LOADED ? ST_LOADED : u.state == TAB_LOAD_FAILED ? ST_FAILED : ST_LOADING;
        if (t->state == ST_LOADED && !t->loaded_ms) t->loaded_ms = ui_now_ms();
        if (t->state == ST_LOADED) spare_make(t);
        if (t->state == ST_FAILED && t->hold_id) { hold_drop(t); show_content(&g_wins[t->win]); }
        if (!g_quiet) InvalidateRect(g_wins[t->win].wnd, NULL, FALSE);
        return;
    case TU_WANT_WEBGPU: {
        /* For this tab only: the id is the channel's, not the tab's word. */
        UcTab w = { t->id };
        chan_send(&g_coord, UC_WEBGPU, &w, sizeof(w), 1000);
        return;
    }
    case TU_NAVIGATE:
        /* A new tab only for a click the user gave this tab (ui_core.h). */
        if (u.new_tab && !ui_may_open_tab(&t->gesture, GetTickCount())) {
            ui_log("[ui] tab %u may not open a tab now (no click): %s", t->id, u.text);
            return;
        }
        {
            /* (when, by the clock scripts and tab traces log: how long a click took to become this) */
            FILETIME ft_;
            GetSystemTimePreciseAsFileTime(&ft_);
            ULARGE_INTEGER t_ = { .LowPart = ft_.dwLowDateTime, .HighPart = ft_.dwHighDateTime };
            ui_log("[ui] %.1f tab %u navigates to %s%s", (double)(t_.QuadPart % 1000000000ull) / 1e4, t->id, u.text, u.new_tab ? " (new tab)" : "");
        }
        if (u.new_tab) open_tab_in(t->win, u.text);
        else navigate(t, u.text);
        return;
    default:
        return;
    }
}

static void from_gpu(void) {
    if (g_gpu_rx.type == GU_SHOWN && g_gpu_rx.total == sizeof(GuShown)) {
        GuShown x;
        memcpy(&x, g_gpu_rx.buf, sizeof(x));
        Tab *t = tab_by_id(x.tab);
        /* Shown in the window it is in now (not one it was dragged out of). */
        if (t && g_wins[t->win].content == (HWND)(uintptr_t)x.hwnd) {
            t->shown = true;
            hold_drop(t);       /* (paint holding: the new page is up) */
            show_content(&g_wins[t->win]);
        }
    }
}

static void drain_gpu(void) {
    int r;
    while (g_have_gpu && (r = big_recv(&g_gpu, &g_gpu_rx)) > 0) from_gpu();
    if (g_have_gpu && r < 0) {
        ui_log("[ui] the GPU process broke its channel");
        chan_close(&g_gpu);
        g_have_gpu = false;
    }
}

static void drain_all(void) {
    static ChanMsg m;
    int r;
    while ((r = chan_recv(&g_coord, &m)) > 0) from_coord(&m);
    if (r < 0) ExitProcess(3);
    drain_gpu();
    for (int i = 0; i < MAX_TABS; i++) {
        Tab *t = &g_tabs[i];
        while (t->used && t->started && (r = chan_recv(&t->chan, &m)) > 0) from_tab(t, &m);
        if (t->used && t->started && r < 0) {
            ui_log("[ui] tab %u broke its channel", t->id);
            end_process(t);
            t->state = ST_CRASHED;
            snprintf(t->title, sizeof(t->title), "Crashed");
            update_tab(t);
        }
    }
}

/* ---- painting ----------------------------------------------------------------- */

static RECT tab_rect(const Win *w, int i) {
    int avail = w->cw - NEW_TAB_W - 8;
    int tw = w->n ? avail / w->n : TAB_MAX_W;
    if (tw > TAB_MAX_W) tw = TAB_MAX_W;
    RECT r = { 4 + i * tw, 4, 4 + (i + 1) * tw - 2, STRIP_H };
    return r;
}

static RECT close_rect(RECT tr) {
    RECT r = { tr.right - 22, tr.top + 7, tr.right - 6, tr.top + 23 };
    return r;
}

static RECT new_tab_rect(const Win *w) {
    RECT last = w->n ? tab_rect(w, w->n - 1) : (RECT){ 0, 4, 2, STRIP_H };
    RECT r = { last.right + 4, 6, last.right + 4 + NEW_TAB_W - 6, STRIP_H - 4 };
    return r;
}

/* The strip position a tab dropped at client x would take. */
static int drop_pos(const Win *w, int x) {
    for (int i = 0; i < w->n; i++) {
        RECT r = tab_rect(w, i);
        if (x < (r.left + r.right) / 2) return i;
    }
    return w->n;
}

static void fill(HDC dc, RECT r, COLORREF c) {
    HBRUSH b = CreateSolidBrush(c);
    FillRect(dc, &r, b);
    DeleteObject(b);
}

/* The loading bar under the address bar: how far tab t's page has come, as
 * Chrome's does without knowing the page's size: most of the way with time
 * until its first frame, more until it has loaded, then full for a moment.
 * 0: none to draw. */
#define BAR_H 3
static double bar_progress(Tab *t) {
    if (!t || !t->used || t->spare) return 0.0;
    double now = ui_now_ms(), p;
    if (t->state == ST_FAILED || t->state == ST_CRASHED) return 0.0;
    if (t->state == ST_LOADED) {
        if (!t->loaded_ms || now - t->loaded_ms > 250.0) return 0.0;
        p = 1.0;
    } else if (t->state == ST_STARTING || t->state == ST_LOADING) {
        double since = now - t->start_ms;
        p = 0.1 + 0.6 * (1.0 - exp(-since / 1200.0));
        if (t->frame_ms) p = 0.75 + 0.2 * (1.0 - exp(-(now - t->frame_ms) / 1200.0));
    } else {
        return 0.0;
    }
    if (p < t->bar) p = t->bar;
    t->bar = p;
    return p;
}

static void paint_to(const Win *w, HDC dc, int cw, int ch) {
    fill(dc, (RECT){ 0, 0, cw, CONTENT_Y }, RGB(222, 225, 230));
    SelectObject(dc, g_font);
    SetBkMode(dc, TRANSPARENT);
    for (int i = 0; i < w->n; i++) {
        RECT r = tab_rect(w, i);
        fill(dc, r, i == w->active ? RGB(255, 255, 255) : RGB(232, 234, 237));
        RECT tr = { r.left + 10, r.top, r.right - 26, r.bottom };
        const Tab *t = &g_tabs[w->order[i]];
        wchar_t buf[PROTO_TITLE_MAX + 16];
        const char *label = t->title[0] ? t->title : t->state <= ST_LOADING ? "Loading..." : t->url;
        wide(label, buf, PROTO_TITLE_MAX + 1);
        SetTextColor(dc, RGB(32, 33, 36));
        DrawTextW(dc, buf, -1, &tr, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
        DrawTextW(dc, L"\x00d7", -1, (RECT[]){ close_rect(r) }, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
    }
    RECT nt = new_tab_rect(w);
    DrawTextW(dc, L"+", -1, &nt, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
    {
        const Tab *bt = active_tab(w);
        double p = bt ? bar_progress((Tab *)bt) : 0.0;
        if (p > 0.0) fill(dc, (RECT){ 0, CONTENT_Y - BAR_H, (int)(cw * p + 0.5), CONTENT_Y }, RGB(26, 115, 232));
    }

    /* Under the content window, when it is shown: what to show until then. */
    RECT content = { 0, CONTENT_Y, cw, ch };
    const Tab *t = active_tab(w);
    fill(dc, content, RGB(255, 255, 255));
    if (!(t && t->started && t->shown)) {
        const wchar_t *msg = !t ? L"" : t->state == ST_FAILED ? L"This page could not be loaded."
                           : t->state == ST_CRASHED ? L"This tab's process ended." : L"Loading...";
        SetTextColor(dc, RGB(95, 99, 104));
        DrawTextW(dc, msg, -1, &content, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
    }
}

static void paint_window(Win *w) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(w->wnd, &ps);
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, w->cw, w->ch);
    HGDIOBJ old = SelectObject(mem, bmp);
    paint_to(w, mem, w->cw, w->ch);
    BitBlt(dc, 0, 0, w->cw, w->ch, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(w->wnd, &ps);
}

/* A content window's pixels, from the GPU process (BGRX, top-down, into a
 * malloc'd *px): false if it shows nothing. */
/* (rle: *px is an .rle file's bytes, *len of them) */
static bool content_pixels_then(const Win *w, uint8_t **px, uint32_t *pw, uint32_t *ph, void (*then)(void),
                                bool rle, size_t *len) {
    UgShot q = { (uint64_t)(uintptr_t)w->content, rle ? 1u : 0u, 0 };
    if (!g_have_gpu || !big_send(&g_gpu, UG_SHOT, &q, sizeof(q), NULL, 0, NULL, 0, 1000)) return false;
    /* (while the GPU process reads them back) */
    if (then) then();
    DWORD start = GetTickCount();
    while (GetTickCount() - start < 10000) {
        int r = big_recv(&g_gpu, &g_gpu_rx);
        if (r < 0) return false;
        if (r == 0) {
            chan_wait(&g_gpu, 50);
            continue;
        }
        if (g_gpu_rx.type != GU_SHOT) {
            from_gpu();
            continue;
        }
        GuShot s;
        if (g_gpu_rx.total < sizeof(s)) return false;
        memcpy(&s, g_gpu_rx.buf, sizeof(s));
        size_t bytes = g_gpu_rx.total - sizeof(s);
        if (!s.width || !s.height || s.width > SURFACE_MAX_W || s.height > SURFACE_MAX_H ||
            (rle ? bytes < 12 : bytes != (size_t)s.width * s.height * 4))
            return false;
        *px = (uint8_t *)malloc(bytes);
        if (!*px) return false;
        memcpy(*px, g_gpu_rx.buf + sizeof(s), bytes);
        *pw = s.width;
        *ph = s.height;
        if (len) *len = bytes;
        return true;
    }
    return false;
}

static bool content_pixels(const Win *w, uint8_t **px, uint32_t *pw, uint32_t *ph) {
    return content_pixels_then(w, px, pw, ph, NULL, false, NULL);
}

/* The content alone (the page as the GPU process drew it), saved as a
 * 24-bit BMP, or for a path ending ".rle" run-length encoded (by the GPU
 * process: "CBRL", width, height, then runs of a uint16 count and B, G, R): what
 * reftests compare. */
static bool save_content_shot_then(const Win *w, const char *path, void (*then)(void)) {
    uint8_t *px = NULL;
    uint32_t pw = 0, ph = 0;
    size_t plen = strlen(path), len = 0;
    /* (.rle: encoded by the GPU process, as the file is) */
    bool rle = plen > 4 && !_stricmp(path + plen - 4, ".rle");
    if (!IsWindowVisible(w->content) || !content_pixels_then(w, &px, &pw, &ph, then, rle, &len)) return false;
    if (rle) {
        HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        DWORD wrote = 0;
        bool ok = h != INVALID_HANDLE_VALUE && WriteFile(h, px, (DWORD)len, &wrote, NULL) && wrote == len;
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        free(px);
        return ok;
    }
    uint32_t stride = (pw * 3 + 3) & ~3u;
    BITMAPFILEHEADER fh;
    BITMAPINFOHEADER bh;
    memset(&fh, 0, sizeof(fh));
    memset(&bh, 0, sizeof(bh));
    fh.bfType = 0x4d42;
    fh.bfOffBits = sizeof(fh) + sizeof(bh);
    fh.bfSize = fh.bfOffBits + stride * ph;
    bh.biSize = sizeof(bh);
    bh.biWidth = (LONG)pw;
    bh.biHeight = (LONG)ph;                    /* bottom-up */
    bh.biPlanes = 1;
    bh.biBitCount = 24;
    bh.biCompression = BI_RGB;
    /* (the whole file made here, then one write: row by row through stdio
     * was hundreds of system calls a screenshot) */
    size_t total = fh.bfSize;
    uint8_t *file = (uint8_t *)calloc(1, total);
    bool ok = false;
    if (file) {
        memcpy(file, &fh, sizeof(fh));
        memcpy(file + sizeof(fh), &bh, sizeof(bh));
        uint8_t *row = file + fh.bfOffBits;
        for (uint32_t y = ph; y-- > 0; row += stride) {
            const uint8_t *s = px + (size_t)y * pw * 4;
            for (uint32_t x = 0; x < pw; x++) memcpy(row + x * 3, s + x * 4, 3);   /* (BGRA to BGR) */
        }
        HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        DWORD wrote = 0;
        ok = h != INVALID_HANDLE_VALUE && WriteFile(h, file, (DWORD)total, &wrote, NULL) && wrote == total;
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
    free(file);
    free(px);
    return ok;
}

/* Window w as the user sees it, with the address bar, saved as a BMP. */
static bool save_shot(const Win *w, const char *path) {
    HDC wdc = GetDC(w->wnd);
    HDC mem = CreateCompatibleDC(wdc);
    BITMAPINFO bi;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w->cw;
    bi.bmiHeader.biHeight = w->ch;             /* bottom-up, as BMP files are */
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 24;
    bi.bmiHeader.biCompression = BI_RGB;
    void *bits = NULL;
    HBITMAP dib = CreateDIBSection(wdc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    HGDIOBJ old = SelectObject(mem, dib);
    paint_to(w, mem, w->cw, w->ch);
    /* The content, as the GPU process drew it. */
    uint8_t *px = NULL;
    uint32_t pw = 0, ph = 0;
    if (IsWindowVisible(w->content) && content_pixels(w, &px, &pw, &ph)) {
        BITMAPINFO pi;
        memset(&pi, 0, sizeof(pi));
        pi.bmiHeader.biSize = sizeof(pi.bmiHeader);
        pi.bmiHeader.biWidth = (LONG)pw;
        pi.bmiHeader.biHeight = -(LONG)ph;
        pi.bmiHeader.biPlanes = 1;
        pi.bmiHeader.biBitCount = 32;
        pi.bmiHeader.biCompression = BI_RGB;
        SetDIBitsToDevice(mem, 0, CONTENT_Y, pw, ph, 0, 0, 0, ph, px, &pi, DIB_RGB_COLORS);
        free(px);
    }
    /* The address bar is a child window: draw it too. */
    RECT ar;
    GetWindowRect(w->addr, &ar);
    MapWindowPoints(NULL, w->wnd, (POINT *)&ar, 2);
    SetViewportOrgEx(mem, ar.left, ar.top, NULL);
    SendMessageW(w->addr, WM_PRINT, (WPARAM)mem, PRF_CLIENT | PRF_NONCLIENT | PRF_ERASEBKGND);
    SetViewportOrgEx(mem, 0, 0, NULL);
    GdiFlush();
    int stride = ((w->cw * 3) + 3) & ~3;
    BITMAPFILEHEADER fh;
    memset(&fh, 0, sizeof(fh));
    fh.bfType = 0x4d42;
    fh.bfOffBits = sizeof(fh) + sizeof(bi.bmiHeader);
    fh.bfSize = fh.bfOffBits + (DWORD)stride * w->ch;
    FILE *f = fopen(path, "wb");
    bool ok = false;
    if (f) {
        fwrite(&fh, sizeof(fh), 1, f);
        fwrite(&bi.bmiHeader, sizeof(bi.bmiHeader), 1, f);
        fwrite(bits, (size_t)stride, (size_t)w->ch, f);
        fclose(f);
        ok = true;
    }
    SelectObject(mem, old);
    DeleteObject(dib);
    DeleteDC(mem);
    ReleaseDC(w->wnd, wdc);
    return ok;
}

/* ---- input ------------------------------------------------------------------- */

static void send_active(Win *w, uint16_t type, const void *p, uint32_t n) {
    Tab *t = active_tab(w);
    bool gesture = type == UT_CLICK;
    if (type == UT_MOUSE) gesture = ((const UtMouse *)p)->kind != UT_MOUSE_MOVE;
    if (type == UT_KEY) gesture = ((const UtKey *)p)->kind == UT_KEY_DOWN && !strcmp(((const UtKey *)p)->key, "Enter");
    if (t && t->started && chan_send(&t->chan, type, p, n, 100) && gesture)
        ui_gesture(&t->gesture, GetTickCount());    /* lets it open one tab */
}

/* To the tab and, so the content moves at once, to the GPU process (over a
 * box that may take it, the tab decides: its next frame shows what moved).
 * x < 0: no place, the viewport's. */
static void scroll_at(Win *w, int dy, int x, int y) {
    Tab *t = active_tab(w);
    if (!t || !t->started || !t->frames) return;   /* (no frame of its page yet: the last page shows, not this one to scroll) */
    UtScroll s = { dy, ++t->scroll_seq, x, y };
    chan_send(&t->chan, UT_SCROLL, &s, sizeof(s), 100);
    if (x >= 0) {
        int64_t py = (int64_t)y + t->frame.scroll_y;
        for (uint32_t i = 0; i < t->scroll_boxes.n; i++) {
            const int32_t *b = t->scroll_boxes.box[i];
            if (x >= b[0] && x < b[2] && py >= b[1] && py < b[3]) return;
        }
    }
    UgScroll g = { t->id, s.seq, dy };
    if (g_have_gpu) big_send(&g_gpu, UG_SCROLL, &g, sizeof(g), NULL, 0, NULL, 0, 100);
}

static void scroll(Win *w, int dy) { scroll_at(w, dy, -1, -1); }

/* Whether (x, y) of the content is over one of the page's scrollers (a
 * wheel there is the tab's alone to act on). */
static bool over_scroll_box(const Tab *t, int x, int y) {
    if (x < 0) return false;
    int64_t py = (int64_t)y + t->frame.scroll_y;
    for (uint32_t i = 0; i < t->scroll_boxes.n; i++) {
        const int32_t *b = t->scroll_boxes.box[i];
        if (x >= b[0] && x < b[2] && py >= b[1] && py < b[3]) return true;
    }
    return false;
}

/* A step of t's smooth scroll to the tab, and (the viewport's) to the GPU
 * process, which moves nothing for it: it follows the curve, and learns
 * from the step how far along it the tab's frames will be. */
static void smooth_send(Tab *t, int64_t step) {
    if (!step) return;
    int32_t dy = (int32_t)(step > 100000000 ? 100000000 : step < -100000000 ? -100000000 : step);
    t->sc_sent += dy;
    UtScroll s = { dy, ++t->scroll_seq, t->sc_x, t->sc_y };
    chan_send(&t->chan, UT_SCROLL, &s, sizeof(s), 100);
    t->sc_ring[t->sc_rn % 64].seq = s.seq;
    t->sc_ring[t->sc_rn % 64].cum = t->sc_sent;
    t->sc_rn++;
    if (t->sc_box) return;
    UgScroll g = { t->id, s.seq, dy, 1, t->sc_sent };
    if (g_have_gpu) big_send(&g_gpu, UG_SCROLL, &g, sizeof(g), NULL, 0, NULL, 0, 100);
}

static void smooth_curve_to_gpu(Tab *t) {
    if (t->sc_box || !g_have_gpu) return;
    UgScrollCurve q = { t->id, 0, t->sc.t0, t->sc.dur, t->sc.from, t->sc.to, t->sc.x1, t->sc.y1, t->sc.x2, t->sc.y2 };
    big_send(&g_gpu, UG_SCROLL_CURVE, &q, sizeof(q), NULL, 0, NULL, 0, 100);
}

/* Where t's last frame was along its smooth scrolls (the sum after the last
 * step it had). */
static int64_t smooth_seen(const Tab *t) {
    uint32_t n = t->sc_rn < 64 ? t->sc_rn : 64;
    for (uint32_t k = 0; k < n; k++) {
        uint32_t i = (t->sc_rn - 1 - k) % 64;
        if ((int32_t)(t->sc_ring[i].seq - t->frame.scroll_seq) <= 0) return t->sc_ring[i].cum;
    }
    return n ? t->sc_ring[(t->sc_rn - n) % 64].cum : t->sc_sent;   /* (none it had: about the oldest kept) */
}

/* Its smooth scroll ended where it was going (the tab sent the rest). */
static void smooth_finish(Tab *t) {
    if (!t->sc_on) return;
    smooth_send(t, (int64_t)llround(t->sc.to) - t->sc_sent);
    t->sc = sc_make(ui_now_ms(), (double)t->sc_sent, (double)t->sc_sent, 0.0);
    t->sc.dur = 0.0;
    smooth_curve_to_gpu(t);
    t->sc_on = false;
}

/* A scroll the user asked for (a wheel notch, a key), animated as Chrome
 * animates one (scroll_curve.h): from where the page is now to where it was
 * going plus dy, at the speed it has.  Over a scroller of the page's the
 * tab moves it, step by step; else the viewport, which the GPU process shows
 * along the curve at every vsync. */
static bool g_smooth_fine;      /* (1 ms timer resolution while one runs) */
static void smooth_scroll(Win *w, int dy, int x, int y) {
    Tab *t = active_tab(w);
    if (!t || !t->started || !dy || !t->frames) return;   /* (no frame of its page yet: the last page shows, not this one to scroll) */
    bool box = over_scroll_box(t, x, y);
    if (t->sc_on && (box != t->sc_box || (box && (abs(x - t->sc_x) > 8 || abs(y - t->sc_y) > 8))))
        smooth_finish(t);       /* (another thing to scroll: the last one where it was going) */
    double now = ui_now_ms();
    double pos = t->sc_on ? sc_at(&t->sc, now) : (double)t->sc_sent;
    double v = t->sc_on ? sc_velocity(&t->sc, now) : 0.0;
    double target = t->sc_on ? t->sc.to : (double)t->sc_sent;
    /* (the other way: from where it is, at rest) */
    if (t->sc_on && fabs(target - pos) >= 0.5 && (dy > 0) != (target > pos)) { target = (double)llround(pos); v = 0.0; }
    if ((dy > 0) != (v > 0.0)) v = 0.0;
    target += dy;
    /* (no further than the page goes, Home and End: where its last frame
     * was, moved as far as the curve has gone since) */
    if (!box && t->has_frame) {
        double max = t->frame.content_height > t->frame.height ? (double)(t->frame.content_height - t->frame.height) : 0.0;
        double at = (double)t->frame.scroll_y + (pos - (double)smooth_seen(t));
        double end = at + (target - pos);
        if (end > max) target -= end - max;
        if (end < 0.0) target -= end;
        /* (an estimate of where the page ends, which can be behind: it shortens a
         * scroll, never turns it back) */
        if (dy > 0 && target < pos) target = pos;
        if (dy < 0 && target > pos) target = pos;
        target = (double)llround(target);
        if (fabs(target - pos) < 0.5 && !t->sc_on) return;
    } else if (!t->has_frame) {
        if (target - pos > 1e6) target = pos + 1e6;
        if (target - pos < -1e6) target = pos - 1e6;
        target = (double)llround(target);
    }
    t->sc = sc_make(now, pos, target, v);
    t->sc_on = true;
    t->sc_box = box;
    t->sc_x = x;
    t->sc_y = y;
    t->sc_step_at = 0.0;
    smooth_curve_to_gpu(t);
    if (!g_smooth_fine) { timeBeginPeriod(1); g_smooth_fine = true; }
}

/* The tab's steps of the smooth scrolls running (every 8 ms or so: its
 * frames come as they can, the screen follows the curve itself); true while
 * any runs. */
static bool smooth_step(void) {
    bool any = false;
    double now = ui_now_ms();
    for (int i = 0; i < MAX_TABS; i++) {
        Tab *t = &g_tabs[i];
        if (!t->used || !t->sc_on) continue;
        if (!t->started) { t->sc_on = false; continue; }
        any = true;
        bool done = !sc_running(&t->sc, now);
        if (!done && now - t->sc_step_at < 8.0) continue;
        t->sc_step_at = now;
        smooth_send(t, (int64_t)llround(sc_at(&t->sc, now)) - t->sc_sent);
        if (done) t->sc_on = false;
    }
    if (!any && g_smooth_fine) { timeEndPeriod(1); g_smooth_fine = false; }
    return any;
}

/* The mouse over the content, to the page (its own events, hover, focus,
 * what a click does). */
static void mouse_to_page(Win *w, uint32_t kind, int x, int y, uint32_t button) {
    if (kind == UT_MOUSE_MOVE && x == w->last_mx && y == w->last_my) return;
    { static int tr = -1; if (tr < 0) tr = getenv("CYBER_TRACE_STEPS") ? 1 : 0;
      if (tr && kind != UT_MOUSE_MOVE) ui_log("[input] %.1f mouse %s %d,%d button %u", ui_now_ms(), kind == UT_MOUSE_DOWN ? "down" : "up", x, y - CONTENT_Y, button); }
    w->last_mx = x;
    w->last_my = y;
    UtMouse m = { kind, x, y - CONTENT_Y, button, ui_now_ms() };
    send_active(w, UT_MOUSE, &m, sizeof(m));
}

/* A key to the page: its name (KeyboardEvent.key) or a character typed. */
static void key_to_page(Win *w, uint32_t kind, const char *key, uint32_t flags) {
    UtKey k;
    memset(&k, 0, sizeof(k));
    k.kind = kind;
    k.flags = flags;
    snprintf(k.key, sizeof(k.key), "%s", key);
    send_active(w, UT_KEY, &k, sizeof(k));
}

static const char *key_name(WPARAM vk) {
    switch (vk) {
    case VK_LEFT: return "ArrowLeft";
    case VK_RIGHT: return "ArrowRight";
    case VK_UP: return "ArrowUp";
    case VK_DOWN: return "ArrowDown";
    case VK_PRIOR: return "PageUp";
    case VK_NEXT: return "PageDown";
    case VK_HOME: return "Home";
    case VK_END: return "End";
    case VK_RETURN: return "Enter";
    case VK_BACK: return "Backspace";
    case VK_TAB: return "Tab";
    case VK_ESCAPE: return "Escape";
    case VK_DELETE: return "Delete";
    case VK_SHIFT: return "Shift";
    case VK_CONTROL: return "Control";
    default: return NULL;
    }
}

/* What a scrolling key scrolls the viewport by (0: not one). */
static int key_scroll(Win *w, WPARAM vk) {
    switch (vk) {
    case VK_NEXT: return content_h(w) * 9 / 10;
    case VK_PRIOR: return -content_h(w) * 9 / 10;
    case VK_DOWN: return 40;
    case VK_UP: return -40;
    case VK_HOME: return -100000000;
    case VK_END: return 100000000;
    default: return 0;
    }
}

/* A key down while the window (not its address bar) has the focus: to the
 * page; a scrolling one scrolls here too, smoothly, when nothing on the page
 * takes keys (the tab's last frame says). */
static void key_down(Win *w, WPARAM vk) {
    Tab *t = active_tab(w);
    const char *name = key_name(vk);
    int dy = key_scroll(w, vk);
    bool ui_scrolls = dy && t && t->has_frame && (t->frame.flags & TU_FRAME_KEYS_SCROLL) && GetKeyState(VK_CONTROL) >= 0;
    if (name) key_to_page(w, UT_KEY_DOWN, name, ui_scrolls ? UT_KEY_NO_SCROLL : 0);
    if (ui_scrolls) smooth_scroll(w, dy, -1, -1);
}

/* A character typed (WM_CHAR); the space bar is a page down too when
 * nothing takes it. */
static void char_typed(Win *w, WPARAM ch) {
    if (ch < 0x20 || ch == 0x7f) return;
    Tab *t = active_tab(w);
    bool ui_scrolls = ch == ' ' && t && t->has_frame && (t->frame.flags & TU_FRAME_KEYS_SCROLL);
    wchar_t wc[2] = { (wchar_t)ch, 0 };
    char u8[8];
    if (!WideCharToMultiByte(CP_UTF8, 0, wc, -1, u8, sizeof(u8), NULL, NULL)) return;
    key_to_page(w, UT_KEY_CHAR, u8, ui_scrolls ? UT_KEY_NO_SCROLL : 0);
    if (ui_scrolls) smooth_scroll(w, (GetKeyState(VK_SHIFT) < 0 ? -1 : 1) * content_h(w) * 9 / 10, -1, -1);
}

static void select_tab(Win *w, int i) {
    if (i < 0 || i >= w->n) return;
    w->active = i;
    update_chrome(w);
}

/* The content window: the GPU process presents into it.  Mouse input goes
 * through it to the main window, which sends it to the tab. */
static LRESULT CALLBACK content_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_PAINT) {
        ValidateRect(w, NULL);
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

/* A press on a tab: it may become a drag (DRAG_START px away). */
static struct {
    bool down, dragging;
    int tab;                    /* g_tabs index */
    POINT at;                   /* where it began, client */
} g_drag;

static void mouse_down(int wi, int x, int y) {
    Win *w = &g_wins[wi];
    POINT p = { x, y };
    if (y < STRIP_H) {
        for (int i = 0; i < w->n; i++) {
            RECT r = tab_rect(w, i);
            if (!PtInRect(&r, p)) continue;
            RECT c = close_rect(r);
            if (PtInRect(&c, p)) {
                close_tab(wi, i);
                return;
            }
            select_tab(w, i);
            g_drag.down = true;
            g_drag.dragging = false;
            g_drag.tab = w->order[i];
            g_drag.at = p;
            SetCapture(w->wnd);
            return;
        }
        RECT nt = new_tab_rect(w);
        if (PtInRect(&nt, p)) { open_tab_in(wi, "about:blank"); SetFocus(w->addr); }
        return;
    }
    if (y >= CONTENT_Y) {
        SetFocus(w->wnd);
        w->pressed = true;
        SetCapture(w->wnd);
        mouse_to_page(w, UT_MOUSE_DOWN, x, y, 0);
    }
}

static void mouse_move(int wi, int x, int y) {
    Win *mw = &g_wins[wi];
    if (!g_drag.down && (mw->pressed || y >= CONTENT_Y)) mouse_to_page(mw, UT_MOUSE_MOVE, x, y, 0);
    if (!g_drag.down) return;
    (void)wi;
    if (!g_drag.dragging && abs(x - g_drag.at.x) + abs(y - g_drag.at.y) >= DRAG_START) {
        g_drag.dragging = true;
        SetCursor(LoadCursor(NULL, IDC_SIZEALL));
    }
}

/* The drag ends where the mouse is released: along a strip, onto another
 * window's strip, or anywhere else, into a window of its own. */
static void mouse_up(int wi, int x, int y) {
    Win *mw = &g_wins[wi];
    if (mw->pressed) {
        mw->pressed = false;
        ReleaseCapture();
        mouse_to_page(mw, UT_MOUSE_UP, x, y, 0);
        return;
    }
    if (!g_drag.down) return;
    bool dragging = g_drag.dragging;
    int ti = g_drag.tab;
    g_drag.down = g_drag.dragging = false;
    ReleaseCapture();
    if (!dragging || !g_tabs[ti].used) return;
    POINT sp = { x, y };
    ClientToScreen(g_wins[wi].wnd, &sp);
    HWND under = WindowFromPoint(sp);
    int target = under ? win_of_hwnd(GetAncestor(under, GA_ROOT)) : -1;    if (target >= 0) {
        POINT cp = sp;
        ScreenToClient(g_wins[target].wnd, &cp);
        if (cp.y >= 0 && cp.y < STRIP_H) {
            Win *tw = &g_wins[target];
            int pos = drop_pos(tw, cp.x);
            if (target == g_tabs[ti].win) {
                /* Along its own strip. */
                int cur = -1;
                for (int i = 0; i < tw->n; i++)
                    if (tw->order[i] == ti) cur = i;
                if (cur >= 0 && pos > cur) pos--;
                remove_tab(ti);
                insert_tab(target, ti, pos);
                update_chrome(tw);
            } else {
                move_tab(ti, target, pos);
            }
            return;
        }
    }
    /* Out of every strip: a window of its own (unless it is alone in one,
     * which then just moves). */
    Win *src = &g_wins[g_tabs[ti].win];
    if (src->n == 1) {
        SetWindowPos(src->wnd, NULL, sp.x - 40, sp.y - 10, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
        return;
    }
    detach_tab(ti, sp.x - 40, sp.y - 10);
}

static bool shortcut(int wi, WPARAM key) {
    Win *w = &g_wins[wi];
    bool ctrl = GetKeyState(VK_CONTROL) < 0;
    if (ctrl && key == 'T') { open_tab_in(wi, "about:blank"); SetFocus(w->addr); return true; }
    if (ctrl && key == 'N') {
        int nw = new_window(CW_USEDEFAULT, CW_USEDEFAULT, w->cw, w->ch);
        if (nw >= 0) { open_tab_in(nw, "about:blank"); SetFocus(g_wins[nw].addr); }
        return true;
    }
    if (ctrl && key == 'W') { close_tab(wi, w->active); return true; }
    if (ctrl && key == 'L') { SetFocus(w->addr); SendMessageW(w->addr, EM_SETSEL, 0, -1); return true; }
    if (ctrl && key == VK_TAB && w->n) { select_tab(w, (w->active + 1) % w->n); return true; }
    return false;
}

static LRESULT CALLBACK addr_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    int wi = win_of_hwnd(GetParent(h));
    if (wi >= 0 && msg == WM_KEYDOWN && shortcut(wi, wp)) return 0;
    if (wi >= 0 && msg == WM_KEYDOWN && wp == VK_RETURN) {
        Win *w = &g_wins[wi];
        wchar_t wbuf[PROTO_URL_MAX];
        char in[PROTO_URL_MAX], url[PROTO_URL_MAX + 16];
        GetWindowTextW(h, wbuf, PROTO_URL_MAX);
        WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, in, sizeof(in), NULL, NULL);
        typed_url(in, url, sizeof(url));
        Tab *t = active_tab(w);
        if (!t) open_tab_in(wi, url);
        else navigate(t, url);
        SetFocus(w->wnd);
        return 0;
    }
    if (msg == WM_CHAR && (wp == '\r' || wp == '\n')) return 0;
    return CallWindowProcW(g_addr_proc, h, msg, wp, lp);
}

static LRESULT CALLBACK wnd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    int wi = win_of_hwnd(h);
    if (wi < 0) return DefWindowProcW(h, msg, wp, lp);
    Win *w = &g_wins[wi];
    switch (msg) {
    case WM_PAINT:
        paint_window(w);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_ACTIVATE:
        if (LOWORD(wp) != WA_INACTIVE) g_focus = wi;
        break;
    case WM_TIMER:
        drain_all();            /* also during Windows' move and resize loops */
        restart_hung_tabs();
        {
            Tab *at = active_tab(w);
            /* (a hold given up after 10 s: the new page shows what it has, or "Loading...") */
            if (at && at->hold_id && ui_now_ms() - at->hold_ms > 10000.0) { hold_drop(at); show_content(w); }
            /* (the loading bar moving, and gone once it has run out) */
            static double drawn[MAX_WINS];
            double p = at ? bar_progress(at) : 0.0;
            if (!g_quiet && p != drawn[wi]) {
                drawn[wi] = p;
                RECT br = { 0, CONTENT_Y - BAR_H, w->cw, CONTENT_Y };
                InvalidateRect(h, &br, FALSE);
            }
        }
        return 0;
    case WM_SIZE:
        w->cw = LOWORD(lp);
        w->ch = HIWORD(lp);
        if (w->addr) MoveWindow(w->addr, 10, STRIP_H + 5, w->cw - 20, ADDR_H - 10, TRUE);
        if (w->content) MoveWindow(w->content, 0, CONTENT_Y, content_w(w), content_h(w), FALSE);
        for (int i = 0; i < w->n; i++) resize_tab(&g_tabs[w->order[i]]);
        show_content(w);
        InvalidateRect(h, NULL, FALSE);
        return 0;
    case WM_LBUTTONDOWN:
        mouse_down(wi, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        return 0;
    case WM_MOUSEMOVE:
        mouse_move(wi, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        return 0;
    case WM_LBUTTONUP:
        mouse_up(wi, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        return 0;
    case WM_CAPTURECHANGED:
        g_drag.down = g_drag.dragging = false;
        if (w->pressed && (HWND)lp != w->wnd) {
            /* (the press taken from us: let go where the mouse was last) */
            w->pressed = false;
            mouse_to_page(w, UT_MOUSE_UP, w->last_mx, w->last_my, 0);
        }
        return 0;
    case WM_RBUTTONDOWN: case WM_MBUTTONDOWN:
        if (GET_Y_LPARAM(lp) >= CONTENT_Y) mouse_to_page(w, UT_MOUSE_DOWN, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), msg == WM_RBUTTONDOWN ? 2 : 1);
        return 0;
    case WM_RBUTTONUP: case WM_MBUTTONUP:
        if (GET_Y_LPARAM(lp) >= CONTENT_Y) mouse_to_page(w, UT_MOUSE_UP, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), msg == WM_RBUTTONUP ? 2 : 1);
        return 0;
    case WM_MOUSEWHEEL:
    {
        POINT at = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(w->wnd, &at);
        smooth_scroll(w, -GET_WHEEL_DELTA_WPARAM(wp) * 100 / WHEEL_DELTA, at.y >= CONTENT_Y ? at.x : -1, at.y - CONTENT_Y);
        return 0;
    }
    case WM_KEYDOWN:
        if (shortcut(wi, wp)) return 0;
        key_down(w, wp);
        return 0;
    case WM_KEYUP: {
        const char *name = key_name(wp);
        if (name) key_to_page(w, UT_KEY_UP, name, 0);
        return 0;
    }
    case WM_CHAR:
        char_typed(w, wp);
        return 0;
    case WM_CLOSE:
        close_window(wi);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ---- the test script ------------------------------------------------------------ */

static FILE *g_script;
static char g_cmd[PROTO_URL_MAX + 64];
static bool g_cmd_pending;
static DWORD g_cmd_start;
static uint32_t g_cmd_seq;      /* (a new one for each command read) */
/* A waitfile's folder, watched for new names (the loop sleeps on it, not a
 * millisecond timer: six shards' UIs woke a thousand times a second each). */
static HANDLE g_wf_note = INVALID_HANDLE_VALUE;
static char g_wf_dir[MAX_PATH];
static bool g_in_waitfile;

static void watch_folder_of(const char *path) {
    char dir[MAX_PATH];
    size_t n = strlen(path);
    if (n >= sizeof dir) return;
    memcpy(dir, path, n + 1);
    char *slash = NULL;
    for (char *p = dir; *p; p++) if (*p == '/' || *p == '\\') slash = p;
    if (!slash) return;
    *slash = 0;
    if (g_wf_note != INVALID_HANDLE_VALUE && !strcmp(dir, g_wf_dir)) return;
    if (g_wf_note != INVALID_HANDLE_VALUE) FindCloseChangeNotification(g_wf_note);
    g_wf_note = FindFirstChangeNotificationA(dir, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME);
    memcpy(g_wf_dir, dir, strlen(dir) + 1);
}
/* (the line after a shotc, read ahead: a go there starts while the shot is read back) */
static char g_ahead[PROTO_URL_MAX + 64];
static bool g_have_ahead;
static Tab *g_ahead_tab;

static void script_log_cmd(const char *cmd) {
    /* (when, to the millisecond, by the clock tab logs use too: where a script's time goes) */
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    ULARGE_INTEGER t = { .LowPart = ft.dwLowDateTime, .HighPart = ft.dwHighDateTime };
    ui_log("[script] %.1f %s", (double)(t.QuadPart % 1000000000ull) / 1e4, cmd);
}

static bool script_read_line(char *out, size_t cap) {
    for (;;) {
        if (!fgets(out, (int)cap, g_script)) return false;
        out[strcspn(out, "\r\n")] = 0;
        if (out[0] != '#') return true;
    }
}

static void navigate(Tab *t, const char *url);
static void go_ahead(void) {
    char url[PROTO_URL_MAX + 64];
    if (!g_ahead_tab || sscanf(g_ahead, "go %4095s", url) != 1) return;
    script_log_cmd(g_ahead);
    navigate(g_ahead_tab, url);
    g_have_ahead = false;
}

/* Run (or continue) the current command; true when it is done. */
static bool script_command(void) {
    char arg[PROTO_URL_MAX + 64] = "";
    int a = 0, b = 0;
    DWORD now = timeGetTime();   /* (1 ms with the script's timer period; GetTickCount moves in 15.6 ms steps) */
    if (!g_wins[g_focus].used) return true;
    Win *w = &g_wins[g_focus];
    Tab *t = active_tab(w);
    /* waitfile <path> <ms>: until the file exists (a test server says it is done), or ms.
     * (parsed once: it is asked again every millisecond) */
    if (!strncmp(g_cmd, "waitfile ", 9)) {
        static char wf_path[PROTO_URL_MAX + 64];
        static int wf_ms;
        static uint32_t wf_seq;
        if (wf_seq != g_cmd_seq) {
            wf_seq = g_cmd_seq;
            if (sscanf(g_cmd, "waitfile %4095s %d", wf_path, &wf_ms) != 2) wf_path[0] = 0;
            else watch_folder_of(wf_path);
        }
        if (wf_path[0]) {
            /* (its tab gone: nothing will ever write it) */
            bool done = GetFileAttributesA(wf_path) != INVALID_FILE_ATTRIBUTES || now - g_cmd_start >= (DWORD)wf_ms ||
                        (t && t->state == ST_CRASHED);
            g_in_waitfile = !done;
            return done;
        }
    }
    if (sscanf(g_cmd, "open %4095s", arg) == 1) { open_tab_in(g_focus, arg); return true; }
    if (sscanf(g_cmd, "go %4095s", arg) == 1) { if (t) navigate(t, arg); return true; }
    if (sscanf(g_cmd, "wait %d", &a) == 1) return now - g_cmd_start >= (DWORD)a;
    if (!strncmp(g_cmd, "waitload", 8)) {
        int limit = 60000, quiet = 1000;
        sscanf(g_cmd, "waitload %d %d", &limit, &quiet);
        /* Loaded, painted, and no new frame for QUIET ms (default a second). */
        bool done = t && (t->state == ST_FAILED || t->state == ST_CRASHED ||
                          (t->state == ST_LOADED && t->has_frame && now - t->last_frame_tick > (DWORD)quiet));
        bool timed_out = !done && now - g_cmd_start > (DWORD)limit;
        /* From the tab process's start: the first frame, the load event, and
         * the last frame before it went quiet (settled: what the eye sees). */
        if ((done || timed_out) && t)
            ui_log("[script] load timing: first frame %.0f ms, loaded %.0f ms, %s %.0f ms (%u frames)",
                   t->frame_ms ? t->frame_ms - t->start_ms : -1.0, t->loaded_ms ? t->loaded_ms - t->start_ms : -1.0,
                   done ? "settled" : "still painting at timeout, last frame", t->last_frame_ms ? t->last_frame_ms - t->start_ms : -1.0,
                   t->frames);
        if (timed_out) { ui_log("[script] waitload timed out"); return true; }
        return done;
    }
    if (!strncmp(g_cmd, "type ", 5)) { for (const char *c = g_cmd + 5; *c; c++) char_typed(w, (WPARAM)(unsigned char)*c); return true; }
    /* (as the keyboard would: key down and up posted to the window, the message loop
     * translating the down into its WM_CHAR; \b Backspace, \d Delete, \l and \r the
     * arrows left and right, \h Home, \e End, \s a space) */
    if (!strncmp(g_cmd, "keys ", 5)) {
        for (const char *c = g_cmd + 5; *c; c++) {
            WPARAM vk = 0;
            if (c[0] == '\\' && c[1]) {
                const char *esc = "bdlrhes", *at = strchr(esc, c[1]);
                static const WPARAM vks[] = { VK_BACK, VK_DELETE, VK_LEFT, VK_RIGHT, VK_HOME, VK_END, VK_SPACE };
                if (at) { vk = vks[at - esc]; c++; }
            }
            if (!vk) vk = (WPARAM)(VkKeyScanA(*c) & 0xff);
            PostMessageW(w->wnd, WM_KEYDOWN, vk, 1);
            PostMessageW(w->wnd, WM_KEYUP, vk, 0xC0000001);
        }
        return true;
    }
    if (sscanf(g_cmd, "click %d %d", &a, &b) == 2) { UtPoint p = { a, b }; send_active(w, UT_CLICK, &p, sizeof(p)); return true; }
    /* (the mouse moved to x,y of the page, no button: a script's pointer moves, a drag's trail) */
    if (sscanf(g_cmd, "move %d %d", &a, &b) == 2) { mouse_to_page(w, UT_MOUSE_MOVE, a, b + CONTENT_Y, 0); return true; }
    /* (the left button pressed / released at x,y of the page: a drag is down, moves, up) */
    if (sscanf(g_cmd, "down %d %d", &a, &b) == 2) { mouse_to_page(w, UT_MOUSE_DOWN, a, b + CONTENT_Y, 0); return true; }
    if (sscanf(g_cmd, "up %d %d", &a, &b) == 2) { mouse_to_page(w, UT_MOUSE_UP, a, b + CONTENT_Y, 0); return true; }
    if (sscanf(g_cmd, "scroll %d", &a) == 1) { scroll(w, a); return true; }
    { int c_ = 0; if (sscanf(g_cmd, "smoothwheel %d %d %d", &a, &b, &c_) == 3) { smooth_scroll(w, c_, a, b); return true; } }
    { int c; if (sscanf(g_cmd, "wheel %d %d %d", &a, &b, &c) == 3) { scroll_at(w, c, a, b); return true; } }
    if (sscanf(g_cmd, "select %d", &a) == 1) { select_tab(w, a); return true; }
    if (!strncmp(g_cmd, "detach", 6)) {
        if (t) {
            RECT r;
            GetWindowRect(w->wnd, &r);
            detach_tab((int)(t - g_tabs), r.left + 60, r.top + 60);
            ui_log("[script] now in window %d", g_focus);
        }
        return true;
    }
    if (sscanf(g_cmd, "attach %d", &a) == 1) {
        if (t && a >= 0 && a < MAX_WINS && g_wins[a].used && a != g_focus) {
            move_tab((int)(t - g_tabs), a, g_wins[a].n);
            g_focus = a;
        }
        return true;
    }
    if (!strncmp(g_cmd, "dragout", 7) || sscanf(g_cmd, "dragto %d", &a) == 1) {
        /* The mouse's way: press on the active tab, move, release below the
         * window (dragout) or at the end of window a's strip (dragto). */
        if (!t || (g_cmd[4] == 't' && (a < 0 || a >= MAX_WINS || !g_wins[a].used))) return true;
        int wi = g_focus;
        RECT r = tab_rect(w, w->active);
        POINT from = { (r.left + r.right) / 2, STRIP_H / 2 }, to;
        if (g_cmd[4] == 'o') {
            to.x = from.x;
            to.y = w->ch + 150;
        } else {
            RECT nt = new_tab_rect(&g_wins[a]);
            to.x = nt.right + 10;
            to.y = STRIP_H / 2;
            ClientToScreen(g_wins[a].wnd, &to);
            ScreenToClient(w->wnd, &to);
        }
        /* Where a user would drop it, the strip is in sight: on top of other
         * programs' windows for the drop. */
        HWND above = g_cmd[4] == 't' ? g_wins[a].wnd : NULL;
        UINT keep = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE;
        if (above) SetWindowPos(above, HWND_TOPMOST, 0, 0, 0, 0, keep);
        mouse_down(wi, from.x, from.y);
        mouse_move(wi, to.x, to.y);
        mouse_up(wi, to.x, to.y);
        if (above) SetWindowPos(above, HWND_NOTOPMOST, 0, 0, 0, 0, keep);
        ui_log("[script] now in window %d", g_tabs[t - g_tabs].win);
        g_focus = g_tabs[t - g_tabs].win;
        return true;
    }
    if (sscanf(g_cmd, "window %d", &a) == 1) { if (a >= 0 && a < MAX_WINS && g_wins[a].used) g_focus = a; return true; }
    if (!strncmp(g_cmd, "close", 5)) { close_tab(g_focus, w->active); return true; }
    /* topmost / notopmost: the window over other programs' (not activated),
     * so a measurement sees what a user's window in front gets: Windows
     * holds back the presents of one hidden behind others */
    if (!strcmp(g_cmd, "topmost") || !strcmp(g_cmd, "notopmost")) {
        SetWindowPos(w->wnd, g_cmd[0] == 't' ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        return true;
    }
    if (sscanf(g_cmd, "resize %d %d", &a, &b) == 2) {
        RECT r = { 0, 0, a, b };
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        SetWindowPos(w->wnd, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
        return true;
    }
    /* viewport W H: the window sized for content of W x H pixels. */
    if (sscanf(g_cmd, "viewport %d %d", &a, &b) == 2) {
        RECT r = { 0, 0, a, b + CONTENT_Y };
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        SetWindowPos(w->wnd, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
        return true;
    }
    /* shotc PATH: the content alone (shot: the window), once the tab has
     * shown a frame (the frame a page says it is ready after has come by
     * then: it was sent before the page said so). */
    if (sscanf(g_cmd, "shotc %4095s", arg) == 1) {
        drain_all();
        if (t && (!t->has_frame || !t->frames) && now - g_cmd_start < 3000) return false;
        /* (again until the content has a frame to read, for up to 3 s: the
         * first tab's may not be shown yet.  CYBER_UI_FUSE=1: a go next starts
         * once the frame is asked for, not read: off, as a load can be quicker
         * than the GPU process getting to the shot (an engine snapshot's is),
         * and the shot is then of the next page) */
        if (!g_have_ahead && script_read_line(g_ahead, sizeof g_ahead)) g_have_ahead = true;
        bool fuse = g_have_ahead && t && !strncmp(g_ahead, "go ", 3) && getenv("CYBER_UI_FUSE");
        g_ahead_tab = t;
        bool ok = save_content_shot_then(w, arg, fuse ? go_ahead : NULL);
        if (!ok && g_have_ahead && now - g_cmd_start < 3000) return false;
        ui_log("[script] shotc %s: %s", arg, ok ? "saved" : "FAILED");
        return true;
    }
    if (sscanf(g_cmd, "shot %4095s", arg) == 1) {
        drain_all();
        ui_log("[script] shot %s: %s", arg, save_shot(w, arg) ? "saved" : "FAILED");
        return true;
    }
    if (!strncmp(g_cmd, "log ", 4)) { ui_log("[script] %s", g_cmd + 4); return true; }
    if (!strncmp(g_cmd, "quit", 4)) {
        for (int i = MAX_WINS - 1; i >= 0; i--) close_window(i);
        return true;
    }
    if (g_cmd[0]) ui_log("[script] unknown command: %s", g_cmd);
    return true;
}

static void script_step(void) {
    while (g_script) {
        if (!g_cmd_pending) {
            if (g_have_ahead) {
                memcpy(g_cmd, g_ahead, sizeof g_cmd);
                g_have_ahead = false;
            } else if (!script_read_line(g_cmd, sizeof g_cmd)) {
                fclose(g_script); g_script = NULL; return;
            }
            g_cmd_pending = true;
            g_cmd_start = timeGetTime();
            g_cmd_seq++;
            script_log_cmd(g_cmd);
        }
        if (!script_command()) return;
        g_cmd_pending = false;
    }
}

/* (Windows 11 lets a process whose windows aren't seen keep its 1 ms timer only
 * when it says power throttling of timer resolution is off) */
static void keep_fine_timer(void) {
    PROCESS_POWER_THROTTLING_STATE st;
    memset(&st, 0, sizeof st);
    st.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    st.ControlMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION | PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    st.StateMask = 0;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &st, sizeof st);
}

/* ---- main --------------------------------------------------------------------- */

int cb_ui_main(int argc, char **argv) {
    SetProcessDPIAware();
    if (argc < 5 || strcmp(argv[1], "--chan")) { fprintf(stderr, "cb_ui: bad arguments\n"); return 1; }
    if (!chan_attach(&g_coord, spawn_handle_from_arg(argv[2]), spawn_handle_from_arg(argv[3]),
                     spawn_handle_from_arg(argv[4]), 1)) {
        fprintf(stderr, "cb_ui: no channel\n");
        return 1;
    }

    g_font = CreateFontW(-15, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    WNDCLASSW wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = L"CyberBrowser";
    RegisterClassW(&wc);
    WNDCLASSW cc;
    memset(&cc, 0, sizeof(cc));
    cc.lpfnWndProc = content_proc;
    cc.hInstance = wc.hInstance;
    cc.hCursor = LoadCursor(NULL, IDC_ARROW);
    cc.lpszClassName = L"CyberContent";
    RegisterClassW(&cc);
    g_focus = new_window(CW_USEDEFAULT, CW_USEDEFAULT, 1280, 900);
    if (g_focus < 0) return 1;

    for (int i = 5; i < argc; i++) {
        char url[PROTO_URL_MAX + 1];
        size_t n = strlen(argv[i]) / 2;
        if (n > PROTO_URL_MAX) continue;
        for (size_t k = 0; k < n; k++) {
            unsigned v = 0;
            sscanf(argv[i] + 2 * k, "%2x", &v);
            url[k] = (char)v;
        }
        url[n] = 0;
        open_tab_in(g_focus, url);
    }
    g_reuse = getenv("CYBER_TAB_REUSE") != NULL;
    g_quiet = getenv("CYBER_UI_QUIET") != NULL;
    g_reuse_max = getenv("CYBER_TAB_REUSE_MAX") ? atoi(getenv("CYBER_TAB_REUSE_MAX")) : 0;
    const char *script = getenv("CYBER_UI_SCRIPT");
    /* (a script waits in 1 ms steps, not the default 15.6 ms ticks) */
    if (script && *script) { keep_fine_timer(); timeBeginPeriod(1); }
    /* (again for a while: a file just written may be held a moment, by a
     * virus scanner; a run that can't have its script ends rather than
     * waits as a browser nobody drives) */
    for (int tries = 0; script && *script && !g_script && tries < 40; tries++) {
        if (!(g_script = fopen(script, "r"))) Sleep(50);
    }
    if (script && *script && !g_script) {
        ui_log("[ui] cannot open script %s", script);
        return 1;
    }
    if (g_wins[g_focus].n == 0 && !g_script) { open_tab_in(g_focus, "about:blank"); SetFocus(g_wins[g_focus].addr); }

    for (;;) {
        /* Sleep until a window message or a message on any channel. */
        HANDLE waits[MAX_TABS + 3];
        int n = 0;
        bool ready = !chan_arm(&g_coord);
        waits[n++] = chan_event(&g_coord);
        if (g_have_gpu) {
            if (!chan_arm(&g_gpu)) ready = true;
            waits[n++] = chan_event(&g_gpu);
        }
        for (int i = 0; i < MAX_TABS; i++) {
            if (!g_tabs[i].used || !g_tabs[i].started) continue;
            if (!chan_arm(&g_tabs[i].chan)) ready = true;
            waits[n++] = chan_event(&g_tabs[i].chan);
        }
        /* (a script polls every millisecond, but a waitfile wakes on its folder) */
        DWORD timeout = g_script ? 1 : INFINITE;
        if (smooth_step()) timeout = 4;
        bool note = g_script && g_in_waitfile && g_wf_note != INVALID_HANDLE_VALUE;
        if (note) { waits[n++] = g_wf_note; timeout = 20; }
        if (!ready) MsgWaitForMultipleObjectsEx((DWORD)n, waits, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (note && WaitForSingleObject(g_wf_note, 0) == WAIT_OBJECT_0) FindNextChangeNotification(g_wf_note);
        g_in_waitfile = false;
        chan_disarm(&g_coord);
        if (g_have_gpu) chan_disarm(&g_gpu);
        for (int i = 0; i < MAX_TABS; i++)
            if (g_tabs[i].used && g_tabs[i].started) chan_disarm(&g_tabs[i].chan);
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) return 0;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        drain_all();
        script_step();
        tell_visibility();
    }
}
