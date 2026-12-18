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
 *   select I | close | resize W H | shot FILE.bmp | log TEXT | quit | wrclick X Y (right-click; CYBER_LINK_MENU_PICK=n) |
 *   detach (the active tab into a new window) | attach W (into window W) |
 *   dragout | dragto W (the same, dragged with the mouse handlers) |
 *   window W (later commands act on window W) |
 *   type TEXT (as WM_CHAR: where the keys go) | keys TEXT (key presses; \b \d \l \r \h \e \s \n \t: Backspace,
 *   Delete, Left, Right, Home, End, Space, Enter, Escape) |
 *   wclick X Y | wmove X Y | wdrag X1 Y1 X2 Y2 (the window's own mouse messages at its client x,y: the UI
 *   page's strip as a mouse reaches it) | hit X Y (logs the window's hit test there) */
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
#define CHAN_MSG_MAX_UI 16000   /* (the UI page's state: within a channel message) */
#define RESIZE_EDGE 6           /* px of the frameless window's edge that resize it */

enum { ST_STARTING, ST_LOADING, ST_LOADED, ST_FAILED, ST_CRASHED };

#define TAB_HIST_MAX 50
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
    UiGesture menu_gesture;     /* its last right-click, for a link's menu (TU_NAVIGATE new_tab 2) */
    int reuses;   /* (pages its process has loaded since it started) */
    bool spare;   /* (g_spare: a process for its site's next page, in no window) */
    /* A popup a page opened (window.open, TU_OPEN_POPUP): its opener (g_tabs index + 1, 0 none)
     * and the opener's key for it.  Each of its processes starts empty and is told it has an
     * opener (UT_OPENER) before its page loads (opener_pending: then UT_NAVIGATE). */
    int opener;
    uint32_t opener_key;
    bool opener_pending;
    /* A form's POST its page navigates by (TU_NAV_POST): the TuNavPost message, sent (UT_NAV_POST) to the
     * process that loads its URL just before that UT_NAVIGATE, which then fetches it by POST (NULL: none) */
    uint8_t *nav_post;
    uint32_t nav_post_len;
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
    bool ui;      /* a window's UI tab (started at PROTO_UI_PAGE_URL): the built-in page that draws its tabs, address bar and buttons */
    /* Its session history, for the back and forward buttons: the addresses it showed (each malloc'd), oldest
     * first, hist_at the one it shows.  A page's own in-place changes (TU_URL: pushState) are entries too;
     * going back to one loads it again. */
    char *hist[TAB_HIST_MAX];
    int hist_n, hist_at;
} Tab;

#define MAX_NODRAG 72
typedef struct Win {
    bool used;
    HWND wnd, ui, content;      /* the window (no frame), its UI window (the UI page's surface) and content window */
    int cw, ch;                 /* client size */
    int order[MAX_TABS];        /* its tabs (indices into g_tabs), left to right */
    int n, active;              /* active: index into order, -1 none */
    UgWindow told, told_ui;     /* what the GPU process was last told, of each */
    uint64_t chrome;            /* what its UI page was last told (chrome_key) */
    bool pressed;               /* a button went down on the content: its moves and release are the page's */
    int last_mx, last_my;       /* (the last move sent) */
    bool ptr_in;                /* the mouse was last seen over the window, at ptr_x, ptr_y */
    int ptr_x, ptr_y;
    uint64_t ptr_key;           /* (which page last had it: pointer_refresh) */
    /* The UI page: in its tab (g_tabs index, -1 none), over the window's top (CONTENT_Y), or the whole
     * window while no page is shown (full: it shows the new tab, loading or failed screen there). */
    int uitab;
    bool full, ui_pressed, kb_ui;   /* kb_ui: the keys are the UI page's (its address bar has the focus) */
    int fu;                     /* (counted up: the UI page puts the focus in its address bar) */
    bool dc;                    /* (the UI page's tab drag cancelled: the drop was out of its strip) */
    int drag_key;               /* a tab the UI page is dragging (g_tabs index), -1 none */
    int nnodrag;                /* where the strip is the UI page's to press, not the window's to drag by */
    RECT nodrag[MAX_NODRAG];
    bool maxed;
} Win;

static Chan g_coord;            /* side 1: the UI */
static Tab g_tabs[MAX_TABS];
static Win g_wins[MAX_WINS];
static int g_focus;             /* the window script commands act on */
static uint32_t g_next_id = 1;
static Chan g_gpu;              /* side 0: the UI */
static bool g_have_gpu, g_gpu_before;
static BigRx g_gpu_rx;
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
        if (g_wins[i].used && (g_wins[i].wnd == h || g_wins[i].ui == h || g_wins[i].content == h)) return i;
    return -1;
}

static Tab *active_tab(const Win *w) {
    return w->active >= 0 && w->active < w->n ? &g_tabs[w->order[w->active]] : NULL;
}

static Tab *ui_tab(const Win *w) { return w->uitab >= 0 && g_tabs[w->uitab].used ? &g_tabs[w->uitab] : NULL; }

/* The UI page's size: the window's top, or all of it (full). */
static int ui_w(const Win *w) { int v = w->cw; return v < 1 ? 1 : v > SURFACE_MAX_W ? SURFACE_MAX_W : v; }
/* (the whole window always, under the content window: going between a page and the new tab
 * screen resizes nothing, where a UI window grown and shrunk made the GPU process a new swap chain
 * each time -- a driver wait each, and with the display asleep one that never ended) */
static int ui_h(const Win *w) {
    int v = w->ch;
    return v < 1 ? 1 : v > SURFACE_MAX_H ? SURFACE_MAX_H : v;
}

/* A page that is the new tab screen: about:blank, which the UI page shows in its place. */
static bool blank_tab(const Tab *t) { return t && !strcmp(t->url, "about:blank"); }

/* Each tab's process told whether it is shown (its window's active tab, the
 * window not minimized): a hidden one does not render. */
static void tell_visibility(void) {
    for (int i = 0; i < MAX_TABS; i++) {
        Tab *t = &g_tabs[i];
        if (!t->used || !t->started || !g_wins[t->win].used) continue;
        bool v = (t->ui || active_tab(&g_wins[t->win]) == t) && !IsIconic(g_wins[t->win].wnd);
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
static void resize_tab(Tab *t);
static void pointer_refresh(Win *w);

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
    /* (about:blank: the UI page's new tab screen in its place) */
    bool visible = ((u.tab && t->shown) || held) && !(blank_tab(t) && !held);
    /* The UI page over the whole window while no page shows: its new tab, loading or failed
     * screen there.  The content shown before the UI shrinks back, so nothing black shows between. */
    w->full = !visible;
    if (visible && !IsWindowVisible(w->content)) ShowWindow(w->content, SW_SHOWNA);
    Tab *ut = ui_tab(w);
    UgWindow v = { (uint64_t)(uintptr_t)w->ui, ut && ut->started && ut->has_frame ? ut->id : 0,
                   (uint32_t)ui_w(w), (uint32_t)ui_h(w), 1 };
    if (g_have_gpu && w->ui && memcmp(&v, &w->told_ui, sizeof(v)) != 0 &&
        big_send(&g_gpu, UG_WINDOW, &v, sizeof(v), NULL, 0, NULL, 0, 1000))
        w->told_ui = v;
    bool ui_vis = v.tab && ut->shown;
    if (w->ui && ui_vis != (IsWindowVisible(w->ui) != 0)) ShowWindow(w->ui, ui_vis ? SW_SHOWNA : SW_HIDE);
    if (!visible && IsWindowVisible(w->content)) ShowWindow(w->content, SW_HIDE);
    pointer_refresh(w);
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
    UcOpenTab o = { t->id, (uint32_t)(t->ui ? ui_w(w) : content_w(w)), (uint32_t)(t->ui ? ui_h(w) : content_h(w)) };
    /* (the UI page's URL for the window's UI tab alone: any other tab asked to go there gets a blank page) */
    if (!t->ui && !strcmp(t->url, PROTO_UI_PAGE_URL)) snprintf(t->url, sizeof(t->url), "about:blank");
    const char *u = t->ui ? PROTO_UI_PAGE_URL : t->url;
    size_t n = strlen(u);
    memcpy(msg, &o, sizeof(o));
    memcpy(msg + sizeof(o), u, n);
    chan_send(&g_coord, kind, msg, (uint32_t)(sizeof(o) + n), 1000);
}

static void start_process(Tab *t) { start_process_as(t, UC_OPEN_TAB); }

/* A process for t's URL: a popup's empty first, told of its opener, then sent there (CU_TAB_STARTED). */
static void start_for(Tab *t) {
    if (!t->opener && !t->nav_post) { start_process(t); return; }
    start_process_as(t, UC_OPEN_SPARE);
    t->opener_pending = true;
}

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
    int ws[6] = { w->kb_ui, w->fu, w->maxed, w->full, w->dc, IsWindowVisible(w->content) != 0 };
    h = chrome_mix(h, ws, sizeof ws);
    for (int i = 0; i < w->n; i++) {
        const Tab *t = &g_tabs[w->order[i]];
        int st[5] = { t->state, t->started, t->shown, t->has_frame, w->order[i] };
        h = chrome_mix(h, st, sizeof st);
        h = chrome_mix(h, &t->start_ms, sizeof t->start_ms);
        h = chrome_mix(h, t->title, strlen(t->title) + 1);
        h = chrome_mix(h, t->url, strlen(t->url) + 1);
        int hs[2] = { t->hist_n, t->hist_at };
        h = chrome_mix(h, hs, sizeof hs);
    }
    return h ? h : 1;
}

/* s as a JSON string's contents into out (at most cap - 1 bytes, cut at a character's start). */
static size_t json_str(char *out, size_t cap, const char *s, size_t max) {
    size_t o = 0;
    for (size_t i = 0; s[i] && i < max && o + 8 < cap; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; }
        else if (c < 0x20) o += (size_t)snprintf(out + o, cap - o, "\\u%04x", c);
        else out[o++] = (char)c;
    }
    /* (not in the middle of a UTF-8 character) */
    while (o > 0 && ((unsigned char)out[o - 1] & 0xC0) == 0x80) {
        size_t k = o;
        while (k > 0 && ((unsigned char)out[k - 1] & 0xC0) == 0x80) k--;
        if (k == 0) { o = 0; break; }
        unsigned char lead = (unsigned char)out[k - 1];
        size_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
        if (o - (k - 1) >= need) break;
        o = k - 1;
    }
    out[o] = 0;
    return o;
}

static const char *tab_state_name(const Tab *t) {
    switch (t->state) {
    case ST_STARTING: return "starting";
    case ST_LOADING: return "loading";
    case ST_LOADED: return "loaded";
    case ST_FAILED: return "failed";
    default: return "crashed";
    }
}

/* What the UI page shows, as JSON (__cyberUiState): the tabs (k: their key, the g_tabs index; t
 * title; u URL; s state; f a frame shown; n which load), the active one, what the content area
 * shows (c), maximized (m), whether the keys are its own (kf), the address bar to focus (fu), a tab
 * drag to cancel (dc). */
static void send_ui_state(Win *w) {
    Tab *ut = ui_tab(w);
    if (!ut || !ut->started) return;
    static char js[CHAN_MSG_MAX_UI];
    size_t o = 0, cap = sizeof js;
    char buf[PROTO_URL_MAX * 2 + 64];
    o += (size_t)snprintf(js + o, cap - o, "{\"tabs\":[");
    for (int i = 0; i < w->n && o + 256 < cap; i++) {
        const Tab *t = &g_tabs[w->order[i]];
        /* (the active tab's URL whole, the others' enough to name them) */
        size_t umax = i == w->active ? 6000 : 300;
        if (cap - o < 900 + umax * 2) break;
        o += (size_t)snprintf(js + o, cap - o, "%s{\"k\":%d,\"s\":\"%s\",\"f\":%d,\"n\":%u,\"t\":\"", i ? "," : "", w->order[i],
                              tab_state_name(t), t->has_frame ? 1 : 0, (unsigned)((uint64_t)t->start_ms & 0x7fffffff));
        json_str(buf, sizeof buf, t->title, 300);
        o += (size_t)snprintf(js + o, cap - o, "%s\",\"u\":\"", buf);
        json_str(buf, sizeof buf, t->url, umax);
        o += (size_t)snprintf(js + o, cap - o, "%s\"}", buf);
    }
    Tab *t = active_tab(w);
    const char *c = !t ? "none" : IsWindowVisible(w->content) ? "page" : blank_tab(t) ? "new" :
                    t->state == ST_FAILED ? "failed" : t->state == ST_CRASHED ? "crashed" : "loading";
    /* (bk, fw: whether the active tab can go back, forward) */
    int bk = t && t->hist_n && (t->hist_at > 0 || strcmp(t->url, t->hist[t->hist_at]));
    int fw = t && t->hist_n && t->hist_at + 1 < t->hist_n && !strcmp(t->url, t->hist[t->hist_at]);
    o += (size_t)snprintf(js + o, cap - o, "],\"a\":%d,\"c\":\"%s\",\"m\":%d,\"kf\":%d,\"fu\":%d,\"dc\":%d,\"bk\":%d,\"fw\":%d}", w->active, c,
                          w->maxed ? 1 : 0, w->kb_ui ? 1 : 0, w->fu, w->dc ? 1 : 0, bk, fw);
    if (o < cap) chan_send(&ut->chan, UT_UI_STATE, js, (uint32_t)o, 200);
    w->dc = false;
}

/* CYBER_UI_QUIET: titles, the address and the strip stay as first painted (a
 * test run's six windows, each on a new page 25 times a second, spent a core
 * painting them, and Explorer's taskbar half of one following the titles). */
static bool g_quiet;

static void update_chrome(Win *w) {
    if (!w->used) return;
    show_content(w);
    /* (unchanged: nothing to tell again; a page's load sends several) */
    uint64_t key = chrome_key(w);
    if (key == w->chrome || (g_quiet && w->chrome)) return;
    Tab *ut = ui_tab(w);
    if (!ut || !ut->started || ut->state != ST_LOADED) return;   /* (told once it has loaded: its "ready") */
    w->chrome = key;
    send_ui_state(w);
    /* (the window's title: the taskbar's, the window having no title bar of its own) */
    wchar_t buf[PROTO_TITLE_MAX + 64];
    Tab *t = active_tab(w);
    if (t) {
        wchar_t title[PROTO_TITLE_MAX + 1];
        wide(t->title[0] ? t->title : t->url, title, PROTO_TITLE_MAX + 1);
        _snwprintf(buf, PROTO_TITLE_MAX + 64, L"%ls - CyberBrowser", title);
        buf[PROTO_TITLE_MAX + 63] = 0;
        SetWindowTextW(w->wnd, buf);
    } else {
        SetWindowTextW(w->wnd, L"CyberBrowser");
    }
}

static void hist_note(Tab *t, const char *url, bool replace);
/* (a tab's address noted in its history here too: a new tab's first page, a popup's, a spare's) */
static void update_tab(Tab *t) { hist_note(t, t->url, false); update_chrome(&g_wins[t->win]); }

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

/* UT_NAVIGATE to url, t's form POST to it first (UT_NAV_POST) when it has one for that URL; the POST is used up. */
static bool send_navigate(Tab *t, const char *url, size_t n) {
    if (t->nav_post) {
        TuNavPost np;
        memcpy(&np, t->nav_post, sizeof(np));
        if (np.url_len == n && !memcmp(t->nav_post + sizeof(np), url, n))
            chan_send(&t->chan, UT_NAV_POST, t->nav_post, t->nav_post_len, 1000);
        free(t->nav_post);
        t->nav_post = NULL;
        t->nav_post_len = 0;
    }
    /* (with when it was asked for, after a NUL: the page's time origin, performance.timeOrigin, tab_main.c) */
    char buf[PROTO_URL_MAX + 1 + sizeof(double)];
    if (n > PROTO_URL_MAX) return false;
    double at = ui_now_ms();
    memcpy(buf, url, n);
    buf[n] = 0;
    memcpy(buf + n + 1, &at, sizeof at);
    return chan_send(&t->chan, UT_NAVIGATE, buf, (uint32_t)(n + 1 + sizeof at), 1000);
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
    if (t->opener) chan_send(&t->chan, UT_OPENER, "", 0, 1000);
    t->opener_pending = false;
    if (!send_navigate(t, url, n)) return false;
    ui_log("[ui] tab %u takes the spare process for %s", t->id, url);
    return true;
}

static void hist_free(Tab *t) {
    for (int i = 0; i < t->hist_n; i++) free(t->hist[i]);
    t->hist_n = t->hist_at = 0;
}

/* url as the address t now shows: a new entry after the one it was at (those forward of it dropped), or
 * (replace: a redirect, or the page changing its address while it loads) in place of that one. */
static void hist_note(Tab *t, const char *url, bool replace) {
    if (t->ui || !url || !url[0] || !strcmp(url, "about:blank") || !strcmp(url, PROTO_UI_PAGE_URL)) return;
    if (t->hist_n && !strcmp(t->hist[t->hist_at], url)) return;
    char *c = _strdup(url);
    if (!c) return;
    if (replace && t->hist_n) { free(t->hist[t->hist_at]); t->hist[t->hist_at] = c; return; }
    for (int i = t->hist_n ? t->hist_at + 1 : 0; i < t->hist_n; i++) free(t->hist[i]);
    t->hist_n = t->hist_n ? t->hist_at + 1 : 0;
    if (t->hist_n == TAB_HIST_MAX) {
        free(t->hist[0]);
        memmove(t->hist, t->hist + 1, (TAB_HIST_MAX - 1) * sizeof t->hist[0]);
        t->hist_n--;
    }
    t->hist[t->hist_n] = c;
    t->hist_at = t->hist_n++;
}

static bool g_hist_moving;   /* (navigate() going to a history entry: noted already) */

static void navigate(Tab *t, const char *url) {
    char site[SITE_MAX];
    if (!g_hist_moving) hist_note(t, url, false);
    size_t n = strlen(url);
    if (getenv("CYBER_REUSE_DEBUG"))
        ui_log("[ui] navigate: reuse %d id %u started %d state %d site %s", g_reuse, t->id, t->started, t->state, t->site);
    if (g_reuse && t->id && t->started && t->state != ST_CRASHED && t->site[0] && n <= PROTO_URL_MAX &&
        !(g_reuse_max > 0 && t->reuses >= g_reuse_max) && !fresh_url(url) &&
        url_site(url, site) && !strcmp(site, t->site) && send_navigate(t, url, n)) {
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
    start_for(t);
    update_tab(t);
}

static int new_tab(void) {
    for (int i = 0; i < MAX_TABS; i++)
        if (!g_tabs[i].used) {
            hist_free(&g_tabs[i]);   /* (a closed tab's, kept until its slot is used again) */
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
        start_for(t);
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

static bool spare_take(Tab *t, const char *url);
/* (a new tab's page in the spare process if it is that site's -- as Chrome's new tabs take its spare renderer: a Google
 * Docs document opened in a new tab waited ~70 ms for a process to start before its request went out.
 * CYBER_SPARE_NEW_TABS=0: a new process for each new tab, as before) */
static void start_new_tab(Tab *t, const char *url) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("CYBER_SPARE_NEW_TABS"); on = !(e && e[0] == 0x30); }
    char u[PROTO_URL_MAX + 1];   /* (spare_take writes t->url, which url may be) */
    snprintf(u, sizeof u, "%s", url);
    if (on && spare_take(t, u)) { update_tab(t); return; }
    start_process(t);
}
static void open_tab_in(int wi, const char *url) {
    int ti = new_tab();
    if (ti < 0 || !g_wins[wi].used) return;
    snprintf(g_tabs[ti].url, sizeof(g_tabs[ti].url), "%s", url);
    insert_tab(wi, ti, g_wins[wi].n);
    start_new_tab(&g_tabs[ti], g_tabs[ti].url);
    update_chrome(&g_wins[wi]);
}

/* A new tab for url right after window wi's active one, left in the background (a link's "Open link in new tab"). */
static void open_tab_behind(int wi, const char *url) {
    Win *w = &g_wins[wi];
    int ti = new_tab();
    if (ti < 0 || !w->used) return;
    int was = w->active;
    snprintf(g_tabs[ti].url, sizeof(g_tabs[ti].url), "%s", url);
    insert_tab(wi, ti, was + 1);
    w->active = was;
    start_new_tab(&g_tabs[ti], g_tabs[ti].url);
    update_chrome(w);
}

/* A link's menu (a right-click on a link the page left alone): shown from the window's own message, not from
 * inside the tab's message being read, as TrackPopupMenu runs a message loop of its own. */
#define WM_CYBER_LINK_MENU (WM_APP + 41)
static char g_menu_url[PROTO_URL_MAX + 1];
static void link_menu_post(Tab *t, const char *url) {
    snprintf(g_menu_url, sizeof g_menu_url, "%s", url);
    PostMessageW(g_wins[t->win].wnd, WM_CYBER_LINK_MENU, 0, 0);
}
static int new_window(int x, int y, int cw, int ch);
static void clipboard_set(HWND owner, const char *u8);
static void link_menu_show(int wi) {
    if (wi < 0 || wi >= MAX_WINS || !g_wins[wi].used || !g_menu_url[0]) return;
    Win *w = &g_wins[wi];
    char url[PROTO_URL_MAX + 1];
    snprintf(url, sizeof url, "%s", g_menu_url);
    g_menu_url[0] = 0;
    bool web = !strncmp(url, "http://", 7) || !strncmp(url, "https://", 8);
    HMENU m = CreatePopupMenu();
    if (!m) return;
    UINT fl = MF_STRING | (web ? 0 : MF_GRAYED);
    AppendMenuW(m, fl, 1, L"Open link in new tab");
    AppendMenuW(m, fl, 2, L"Open link in new window");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, 3, L"Copy link address");
    POINT at;
    GetCursorPos(&at);
    SetForegroundWindow(w->wnd);
    /* (CYBER_LINK_MENU_PICK=<n>: item n taken without the menu shown, for scripts) */
    const char *pick_ = getenv("CYBER_LINK_MENU_PICK");
    int cmd = pick_ ? atoi(pick_) : (int)TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, at.x, at.y, 0, w->wnd, NULL);
    if (!web && cmd != 3) cmd = 0;
    DestroyMenu(m);
    ui_log("[ui] link menu for %s: %d", url, cmd);
    if (cmd == 1) open_tab_behind(wi, url);
    else if (cmd == 2) {
        int nw = new_window(CW_USEDEFAULT, CW_USEDEFAULT, w->cw, w->ch);
        if (nw >= 0) open_tab_in(nw, url);
    } else if (cmd == 3) clipboard_set(w->wnd, url);
}

/* Tab ti goes: its opener told (UT_POPUP_GONE), its popups left with none. */
static void popup_links_drop(int ti) {
    Tab *t = &g_tabs[ti];
    if (t->opener) {
        Tab *o = &g_tabs[t->opener - 1];
        TuPopup p = { t->opener_key };
        if (o->used && o->started) chan_send(&o->chan, UT_POPUP_GONE, &p, sizeof(p), 100);
    }
    for (int i = 0; i < MAX_TABS; i++)
        if (g_tabs[i].used && g_tabs[i].opener == ti + 1) g_tabs[i].opener = 0;
}

static void close_window(int wi);

static void close_tab(int wi, int pos) {
    Win *w = &g_wins[wi];
    if (pos < 0 || pos >= w->n) return;
    int ti = w->order[pos];
    int op = g_tabs[ti].opener;
    bool was_active = pos == w->active;
    popup_links_drop(ti);
    end_process(&g_tabs[ti]);
    remove_tab(ti);
    g_tabs[ti].used = false;
    /* (a popup closed: back to its opener, as a popup window's closing shows it) */
    if (op && was_active && g_tabs[op - 1].used && g_tabs[op - 1].win == wi)
        for (int i = 0; i < w->n; i++) if (w->order[i] == op - 1) w->active = i;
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
    UtSize s = { (uint32_t)(t->ui ? ui_w(w) : content_w(w)), (uint32_t)(t->ui ? ui_h(w) : content_h(w)) };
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

/* The window's outline, drawn by the desktop compositor (DWM) as other windows' are: the frame
 * extended a pixel into the client brings back its border and shadow, which a window whose client
 * is all of it (WM_NCCALCSIZE) has none of; square corners, as the strip's.  Cyan while the window
 * is the active one, dim otherwise.  (Windows 11 colours the border; Windows 10 shows the shadow
 * alone.  dwmapi.dll loaded here, not linked: nothing else uses it.) */
static void window_outline(HWND h, bool active, bool first) {
    typedef struct { int l, r, t, b; } Margins;
    static HRESULT (WINAPI *extend)(HWND, const Margins *);
    static HRESULT (WINAPI *set_attr)(HWND, DWORD, LPCVOID, DWORD);
    static int loaded;
    if (!loaded) {
        loaded = 1;
        HMODULE m = LoadLibraryW(L"dwmapi.dll");
        if (m) {
            extend = (HRESULT (WINAPI *)(HWND, const Margins *))(void (*)(void))GetProcAddress(m, "DwmExtendFrameIntoClientArea");
            set_attr = (HRESULT (WINAPI *)(HWND, DWORD, LPCVOID, DWORD))(void (*)(void))GetProcAddress(m, "DwmSetWindowAttribute");
        }
    }
    if (first) {
        if (extend) { Margins mg = { 1, 1, 1, 1 }; extend(h, &mg); }
        if (set_attr) { DWORD corner = 1 /* DWMWCP_DONOTROUND */; set_attr(h, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &corner, sizeof corner); }
    }
    /* (COLORREF: 0x00bbggrr; the page's --cyan #00f0ff, its dim #5a6a8a) */
    DWORD color = active ? 0x00fff000u : 0x008a6a5au;
    if (set_attr) set_attr(h, 34 /* DWMWA_BORDER_COLOR */, &color, sizeof color);
}

/* A window's content window (content_proc): hidden until a frame is presented. */
static HWND make_content(Win *w) {
    return CreateWindowW(L"CyberContent", NULL, WS_CHILD | WS_CLIPSIBLINGS, 0, CONTENT_Y, content_w(w),
                         content_h(w), w->wnd, NULL, GetModuleHandleW(NULL), NULL);
}

/* Its UI window: the GPU process presents the UI page there, as it does a tab's content. */
static HWND make_ui(Win *w) {
    HWND h = CreateWindowW(L"CyberContent", NULL, WS_CHILD | WS_CLIPSIBLINGS, 0, 0, ui_w(w), ui_h(w), w->wnd, NULL,
                           GetModuleHandleW(NULL), NULL);
    /* (below the content window, which covers all of it but the strip while a page shows) */
    if (h) SetWindowPos(h, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    return h;
}

/* The window's UI page: an opaque tab's process, told to become it once it has started. */
static void start_ui_tab(int wi) {
    Win *w = &g_wins[wi];
    int ti = w->uitab;
    if (ti < 0) {
        for (int i = 0; i < MAX_TABS && ti < 0; i++)
            if (!g_tabs[i].used) ti = i;
        if (ti < 0) return;
        memset(&g_tabs[ti], 0, sizeof(Tab));
        w->uitab = ti;
    }
    Tab *t = &g_tabs[ti];
    t->used = true;
    t->ui = true;
    t->win = wi;
    snprintf(t->url, sizeof(t->url), "about:blank");
    w->chrome = 0;
    start_process(t);
}

/* A new window, client size cw x ch, at (x, y) on the screen (CW_USEDEFAULT:
 * where Windows likes).  -1 if there are too many.  It has no frame or title
 * bar of Windows': its UI page draws them, and says where it may be dragged by. */
static int new_window(int x, int y, int cw, int ch) {
    int wi = -1;
    for (int i = 0; i < MAX_WINS && wi < 0; i++)
        if (!g_wins[i].used) wi = i;
    if (wi < 0) return -1;
    Win *w = &g_wins[wi];
    memset(w, 0, sizeof(*w));
    w->used = true;
    w->active = -1;
    w->uitab = -1;
    w->drag_key = -1;
    w->full = true;
    w->cw = cw;
    w->ch = ch;
    HINSTANCE hi = GetModuleHandleW(NULL);
    w->wnd = CreateWindowW(L"CyberBrowser", L"CyberBrowser", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, x, y,
                           cw, ch, NULL, NULL, hi, NULL);
    if (!w->wnd) {
        w->used = false;
        return -1;
    }
    /* (the frame gone: WM_NCCALCSIZE gives the whole window to the client) */
    SetWindowPos(w->wnd, NULL, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    window_outline(w->wnd, true, true);
    w->content = make_content(w);
    w->ui = make_ui(w);
    start_ui_tab(wi);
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
        popup_links_drop(ti);
        end_process(&g_tabs[ti]);
        g_tabs[ti].used = false;
        w->n--;
    }
    if (ui_tab(w)) { end_process(&g_tabs[w->uitab]); g_tabs[w->uitab].used = false; }
    w->uitab = -1;
    UgWindow gone = { (uint64_t)(uintptr_t)w->content, 0, 0, 0 };
    if (g_have_gpu) big_send(&g_gpu, UG_WINDOW, &gone, sizeof(gone), NULL, 0, NULL, 0, 1000);
    UgWindow gone_ui = { (uint64_t)(uintptr_t)w->ui, 0, 0, 0 };
    if (g_have_gpu) big_send(&g_gpu, UG_WINDOW, &gone_ui, sizeof(gone_ui), NULL, 0, NULL, 0, 1000);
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
        ui_log("[ui] tab %u started%s", t->id, t->ui ? " (the window's UI)" : "");
        if (t->win >= 0 && t->win < MAX_WINS) pointer_refresh(&g_wins[t->win]);
        resize_tab(t);          /* in case its window changed size since it was asked for */
        if (t->opener_pending) {
            t->opener_pending = false;
            if (t->opener) chan_send(&t->chan, UT_OPENER, "", 0, 1000);
            send_navigate(t, t->url, strlen(t->url));
        }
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
        if (t->ui) {
            /* (the window's UI: another, unless it keeps ending) */
            static int restarts;
            if (++restarts < 20) start_ui_tab(t->win);
            return;
        }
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
            memset(&w->told_ui, 0, sizeof(w->told_ui));
            /* A new GPU process (not the first): new content windows too.
             * The old ones stay tied to the old process's swap chains, and
             * another can't be made on them (VK_ERROR_NATIVE_WINDOW_IN_USE_KHR). */
            if (g_gpu_before) {
                DestroyWindow(w->content);
                w->content = make_content(w);
                DestroyWindow(w->ui);
                w->ui = make_ui(w);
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

/* Popup tab of g_tabs[ti] by its key, NULL none. */
static Tab *popup_of(int ti, uint32_t key) {
    for (int i = 0; i < MAX_TABS; i++)
        if (g_tabs[i].used && g_tabs[i].opener == ti + 1 && g_tabs[i].opener_key == key) return &g_tabs[i];
    return NULL;
}

static int tab_pos(const Tab *t) {
    const Win *w = &g_wins[t->win];
    for (int i = 0; i < w->n; i++) if (&g_tabs[w->order[i]] == t) return i;
    return -1;
}

/* TU_OPEN_POPUP, TU_POST, TU_POPUP_CLOSE from tab t (not the UI page's). */
static void popup_message(Tab *t, const ChanMsg *m) {
    int ti = (int)(t - g_tabs);
    if (m->type == TU_OPEN_POPUP) {
        if (m->len <= sizeof(TuPopup) || m->len > sizeof(TuPopup) + PROTO_URL_MAX) return;
        TuPopup p;
        memcpy(&p, m->data, sizeof(p));
        char url[PROTO_URL_MAX + 1];
        uint32_t n = m->len - (uint32_t)sizeof(p);
        memcpy(url, m->data + sizeof(p), n);
        url[n] = 0;
        if (!p.key || strlen(url) != n) return;
        Tab *e = popup_of(ti, p.key);
        if (e) {
            /* (opened again by its name: that one goes there, shown) */
            navigate(e, url);
            int ep = tab_pos(e);
            if (ep >= 0 && e->win == t->win) { g_wins[e->win].active = ep; update_chrome(&g_wins[e->win]); }
            return;
        }
        bool web = !strncmp(url, "https://", 8) || !strncmp(url, "http://", 7);
        int ni = web && ui_may_open_tab(&t->gesture, GetTickCount()) ? new_tab() : -1;
        if (ni < 0) {
            ui_log("[ui] tab %u may not open a popup now (no click): %s", t->id, url);
            chan_send(&t->chan, UT_POPUP_GONE, &p, sizeof(p), 100);
            return;
        }
        Tab *nt = &g_tabs[ni];
        snprintf(nt->url, sizeof(nt->url), "%s", url);
        nt->opener = ti + 1;
        nt->opener_key = p.key;
        int pos = tab_pos(t);
        insert_tab(t->win, ni, pos < 0 ? -1 : pos + 1);
        start_for(nt);
        update_chrome(&g_wins[t->win]);
        ui_log("[ui] tab %u opens a popup (key %u): %s", t->id, p.key, url);
        return;
    }
    if (m->type == TU_POPUP_CLOSE) {
        if (m->len != sizeof(TuPopup)) return;
        TuPopup p;
        memcpy(&p, m->data, sizeof(p));
        Tab *c = p.key ? popup_of(ti, p.key) : t->opener ? t : NULL;
        int cp = c ? tab_pos(c) : -1;
        if (cp >= 0) close_tab(c->win, cp);
        return;
    }
    /* TU_POST: from an origin of the sender's own site only (its process is that site's) */
    if (m->len < sizeof(TuPost) || m->len > sizeof(TuPost) + PROTO_POST_MAX) return;
    TuPost h;
    memcpy(&h, m->data, sizeof(h));
    uint32_t rest = m->len - (uint32_t)sizeof(h);
    if (h.target_len > rest || h.source_len > rest - h.target_len || h.source_len >= 512) return;
    char src[512], site[SITE_MAX];
    memcpy(src, m->data + sizeof(h) + h.target_len, h.source_len);
    src[h.source_len] = 0;
    if (strlen(src) != h.source_len || !url_site(src, site) || strcmp(site, t->site)) {
        ui_log("[ui] tab %u posts as %s, not of its site %s: dropped", t->id, src, t->site);
        return;
    }
    Tab *to = NULL;
    uint32_t from = 0;
    if (h.key == 0) { if (t->opener) { to = &g_tabs[t->opener - 1]; from = t->opener_key; } }
    else to = popup_of(ti, h.key);
    if (!to || !to->used || !to->started) return;
    static uint8_t buf[sizeof(TuPost) + PROTO_POST_MAX];
    memcpy(buf, m->data, m->len);
    h.key = from;
    memcpy(buf, &h, sizeof(h));
    chan_send(&to->chan, UT_POST, buf, m->len, 1000);
}

static void ui_command(int wi, const char *cmd);

/* A tab's message, as ui_tab_message (proved) reads it. */
static void from_tab(Tab *t, const ChanMsg *m) {
    static UiTabMsg u;
    if (m->type == TU_UI_CMD) {
        /* (the window's UI page's only: a page's own tab has no say over the browser) */
        if (!t->ui || m->len == 0 || m->len > 4096) return;
        char cmd[4097];
        memcpy(cmd, m->data, m->len);
        cmd[m->len] = 0;
        ui_command(t->win, cmd);
        return;
    }
    if (m->type == TU_OPEN_POPUP || m->type == TU_POST || m->type == TU_POPUP_CLOSE) {
        if (!t->ui) popup_message(t, m);
        return;
    }
    if (t->ui && m->type == TU_NAVIGATE) return;
    if (m->type == TU_URL) {
        /* (the page's address changed in place: shown when it is of the site this tab's process is for, and not
         * the old page's word after the tab was sent elsewhere) */
        char url[PROTO_URL_MAX + 1], site[SITE_MAX];
        if (t->ui || t->nav_wait || m->len == 0 || m->len > PROTO_URL_MAX || memchr(m->data, 0, m->len)) return;
        memcpy(url, m->data, m->len);
        url[m->len] = 0;
        if ((strncmp(url, "https://", 8) && strncmp(url, "http://", 7)) || !url_site(url, site) || !t->site[0] || strcmp(site, t->site))
            return;
        if (!strcmp(url, t->url)) return;
        snprintf(t->url, sizeof(t->url), "%s", url);
        hist_note(t, url, t->state != ST_LOADED);
        update_tab(t);
        return;
    }
    if (m->type == TU_NAV_POST) {
        /* (a form's POST: its URL, strings and body as TuNavPost says, kept for the process that loads it) */
        TuNavPost np;
        if (t->ui || m->len < sizeof(np)) return;
        memcpy(&np, m->data, sizeof(np));
        uint64_t total = (uint64_t)sizeof(np) + np.url_len + np.type_len + np.origin_len + np.ref_len + np.body_len;
        if (total != m->len || np.url_len == 0 || np.url_len > PROTO_URL_MAX || np.type_len > 256 || np.origin_len > 1024 ||
            np.ref_len > PROTO_URL_MAX)
            return;
        const uint8_t *up = m->data + sizeof(np);
        if (memchr(up, 0, np.url_len) || (strncmp((const char *)up, "https://", 8) && strncmp((const char *)up, "http://", 7))) return;
        char url[PROTO_URL_MAX + 1];
        memcpy(url, up, np.url_len);
        url[np.url_len] = 0;
        free(t->nav_post);
        t->nav_post = (uint8_t *)malloc(m->len);
        if (!t->nav_post) { t->nav_post_len = 0; return; }
        memcpy(t->nav_post, m->data, m->len);
        t->nav_post_len = m->len;
        ui_log("[ui] tab %u posts a form to %s (%u bytes)", t->id, url, np.body_len);
        navigate(t, url);
        return;
    }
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
            { FILETIME ft_; GetSystemTimePreciseAsFileTime(&ft_); ULARGE_INTEGER q_ = { .LowPart = ft_.dwLowDateTime, .HighPart = ft_.dwHighDateTime }; LARGE_INTEGER p_; QueryPerformanceCounter(&p_); ui_log("[ui] %.1f tab %u first frame (qpc %.1f)", (double)(q_.QuadPart % 1000000000ull) / 1e4, t->id, (double)p_.QuadPart / 1e4); }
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
        update_chrome(&g_wins[t->win]);
        return;
    case TU_WANT_WEBGPU: {
        /* For this tab only: the id is the channel's, not the tab's word. */
        UcTab w = { t->id };
        chan_send(&g_coord, UC_WEBGPU, &w, sizeof(w), 1000);
        return;
    }
    case TU_NAVIGATE:
        /* A link's menu: only for a right-click the user gave this tab, once (a page can't pop menus by itself) */
        if (u.new_tab == 2) {
            if (!ui_may_open_tab(&t->menu_gesture, GetTickCount())) {
                ui_log("[ui] tab %u may not show a link menu now (no right-click): %s", t->id, u.text);
                return;
            }
            link_menu_post(t, u.text);
            return;
        }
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
        else {
            free(t->nav_post);
            t->nav_post = NULL;
            t->nav_post_len = 0;
            navigate(t, u.text);
        }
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
        if (t && t->ui && g_wins[t->win].ui == (HWND)(uintptr_t)x.hwnd) {
            t->shown = true;
            update_chrome(&g_wins[t->win]);   /* (the UI page told: its screen gives way to the page) */
            return;
        }
        /* Shown in the window it is in now (not one it was dragged out of). */
        if (t && g_wins[t->win].content == (HWND)(uintptr_t)x.hwnd) {
            if (!t->shown) { FILETIME ft_; GetSystemTimePreciseAsFileTime(&ft_); ULARGE_INTEGER q_ = { .LowPart = ft_.dwLowDateTime, .HighPart = ft_.dwHighDateTime }; LARGE_INTEGER p_; QueryPerformanceCounter(&p_); ui_log("[ui] %.1f tab %u shown (qpc %.1f)", (double)(q_.QuadPart % 1000000000ull) / 1e4, t->id, (double)p_.QuadPart / 1e4); }
            t->shown = true;
            hold_drop(t);       /* (paint holding: the new page is up) */
            update_chrome(&g_wins[t->win]);   /* (the UI page told: its screen gives way to the page) */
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
            if (t->ui) { start_ui_tab(t->win); continue; }
            t->state = ST_CRASHED;
            snprintf(t->title, sizeof(t->title), "Crashed");
            update_tab(t);
        }
    }
}


/* A content window's pixels, from the GPU process (BGRX, top-down, into a
 * malloc'd *px): false if it shows nothing. */
/* (rle: *px is an .rle file's bytes, *len of them) */
static bool window_pixels_then(HWND hwnd, uint8_t **px, uint32_t *pw, uint32_t *ph, void (*then)(void),
                               bool rle, size_t *len) {
    UgShot q = { (uint64_t)(uintptr_t)hwnd, rle ? 1u : 0u, 0 };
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

static bool content_pixels_then(const Win *w, uint8_t **px, uint32_t *pw, uint32_t *ph, void (*then)(void),
                                bool rle, size_t *len) {
    return window_pixels_then(w->content, px, pw, ph, then, rle, len);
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

/* Window w as the user sees it, saved as a BMP: the UI page as the GPU process drew it, the
 * content (when shown) under its top. */
static bool save_shot(const Win *w, const char *path) {
    int W = w->cw, H = w->ch;
    if (W < 1 || H < 1) return false;
    uint8_t *img = (uint8_t *)calloc((size_t)W * H, 4);
    if (!img) return false;
    struct { HWND h; int y; bool on; } parts[2] = { { w->ui, 0, IsWindowVisible(w->ui) != 0 },
                                                   { w->content, CONTENT_Y, IsWindowVisible(w->content) != 0 } };
    for (int k = 0; k < 2; k++) {
        uint8_t *px = NULL;
        uint32_t pw = 0, ph = 0;
        if (!parts[k].on || !window_pixels_then(parts[k].h, &px, &pw, &ph, NULL, false, NULL)) continue;
        for (uint32_t y = 0; y < ph && parts[k].y + (int)y < H; y++)
            memcpy(img + ((size_t)(parts[k].y + (int)y) * W) * 4, px + (size_t)y * pw * 4, (size_t)(pw < (uint32_t)W ? pw : (uint32_t)W) * 4);
        free(px);
    }
    uint32_t stride = ((uint32_t)W * 3 + 3) & ~3u;
    BITMAPFILEHEADER fh;
    BITMAPINFOHEADER bh;
    memset(&fh, 0, sizeof(fh));
    memset(&bh, 0, sizeof(bh));
    fh.bfType = 0x4d42;
    fh.bfOffBits = sizeof(fh) + sizeof(bh);
    fh.bfSize = fh.bfOffBits + stride * (uint32_t)H;
    bh.biSize = sizeof(bh);
    bh.biWidth = W;
    bh.biHeight = H;
    bh.biPlanes = 1;
    bh.biBitCount = 24;
    bh.biCompression = BI_RGB;
    uint8_t *file = (uint8_t *)calloc(1, fh.bfSize);
    bool ok = false;
    if (file) {
        memcpy(file, &fh, sizeof(fh));
        memcpy(file + sizeof(fh), &bh, sizeof(bh));
        uint8_t *row = file + fh.bfOffBits;
        for (int y = H; y-- > 0; row += stride)
            for (int x = 0; x < W; x++) memcpy(row + x * 3, img + ((size_t)y * W + x) * 4, 3);
        HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        DWORD wrote = 0;
        ok = h != INVALID_HANDLE_VALUE && WriteFile(h, file, fh.bfSize, &wrote, NULL) && wrote == fh.bfSize;
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
    free(file);
    free(img);
    return ok;
}

/* ---- input ------------------------------------------------------------------- */

static void send_active(Win *w, uint16_t type, const void *p, uint32_t n) {
    Tab *t = active_tab(w);
    bool gesture = type == UT_CLICK;
    if (type == UT_MOUSE) gesture = ((const UtMouse *)p)->kind != UT_MOUSE_MOVE;
    if (type == UT_KEY) gesture = ((const UtKey *)p)->kind == UT_KEY_DOWN && !strcmp(((const UtKey *)p)->key, "Enter");
    if (t && t->started && chan_send(&t->chan, type, p, n, 100) && gesture) {
        ui_gesture(&t->gesture, GetTickCount());    /* lets it open one tab */
        if (type == UT_MOUSE && ((const UtMouse *)p)->kind == UT_MOUSE_UP && ((const UtMouse *)p)->button == 2)
            ui_gesture(&t->menu_gesture, GetTickCount());   /* and show one link menu */
    }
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
            if (x >= b[0] && x < b[2] && py >= b[1] && py < b[3]) {
                /* (a scroller's the GPU process moves until the tab takes it, if the tab said so) */
                UgScroll g = { t->id, s.seq, dy, 2, ((int64_t)x << 32) | (uint32_t)y };
                if (g_have_gpu) big_send(&g_gpu, UG_SCROLL, &g, sizeof(g), NULL, 0, NULL, 0, 100);
                return;
            }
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
    if (t->sc_box) {
        UgScroll g = { t->id, s.seq, dy, 2, ((int64_t)t->sc_x << 32) | (uint32_t)t->sc_y };
        if (g_have_gpu) big_send(&g_gpu, UG_SCROLL, &g, sizeof(g), NULL, 0, NULL, 0, 100);
        return;
    }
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
/* (over a page's scroller each step is the frame the screen shows, the GPU
 * can't follow a curve inside the page: so those go every 2 ms, a frame a
 * vblank or two -- at 8 ms Gemini's chats scrolled at 100 fps on a 500 Hz
 * display. CYBER_BOX_STEP_MS sets it) */
static double box_step_ms(void) {
    static double ms = -1.0;
    if (ms < 0.0) { const char *e = getenv("CYBER_BOX_STEP_MS"); ms = e && atof(e) > 0.0 ? atof(e) : 2.0; }
    return ms;
}

static bool g_box_running;
static bool smooth_step(void) {
    bool any = false;
    g_box_running = false;
    double now = ui_now_ms();
    for (int i = 0; i < MAX_TABS; i++) {
        Tab *t = &g_tabs[i];
        if (!t->used || !t->sc_on) continue;
        if (!t->started) { t->sc_on = false; continue; }
        any = true;
        bool done = !sc_running(&t->sc, now);
        if (t->sc_box) g_box_running = true;
        if (!done && now - t->sc_step_at < (t->sc_box ? box_step_ms() - 0.25 : 8.0)) continue;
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

/* ---- the UI page's input ------------------------------------------------------------- */

/* Where the UI page is: the window's top, or all of it while no page shows. */
static bool in_ui(const Win *w, int y) { return w->full || y < CONTENT_Y; }

/* The mouse to the UI page, at x, y of its viewport (a held press's moves kept in it). */
static void mouse_to_ui(Win *w, uint32_t kind, int x, int y, uint32_t button) {
    Tab *ut = ui_tab(w);
    if (!ut || !ut->started) return;
    if (w->ui_pressed || kind != UT_MOUSE_MOVE) {
        if (x < 0) x = 0;
        if (x >= ui_w(w)) x = ui_w(w) - 1;
        if (y < 0) y = 0;
        if (y >= ui_h(w)) y = ui_h(w) - 1;
    }
    UtMouse m = { kind, x, y, button, ui_now_ms() };
    chan_send(&ut->chan, UT_MOUSE, &m, sizeof(m), 100);
}

static void key_to_ui(Win *w, uint32_t kind, const char *key) {
    Tab *ut = ui_tab(w);
    if (!ut || !ut->started) return;
    UtKey k;
    memset(&k, 0, sizeof(k));
    k.kind = kind;
    snprintf(k.key, sizeof(k.key), "%s", key);
    chan_send(&ut->chan, UT_KEY, &k, sizeof(k), 100);
}

/* An edit for the UI page's address bar (__cyberUiState {"ed":...}): its page has no clipboard
 * (the tab's job forbids it), so the UI reads and writes it: "paste" with the text, "copy" and
 * "cut" for the page to answer with its selection ("clip ..."), "selall". */
static void edit_to_ui(Win *w, const char *ed, const char *text) {
    Tab *ut = ui_tab(w);
    if (!ut || !ut->started) return;
    static char js[PROTO_URL_MAX * 2 + 4200];
    size_t o = (size_t)snprintf(js, sizeof js, "{\"ed\":\"%s\",\"v\":\"", ed);
    if (text) o += json_str(js + o, sizeof js - o - 4, text, 4000);
    o += (size_t)snprintf(js + o, sizeof js - o, "\"}");
    chan_send(&ut->chan, UT_UI_STATE, js, (uint32_t)o, 200);
}

/* The clipboard's text as UTF-8 (malloc'd; NULL: none), and text put on it. */
static char *clipboard_text(HWND owner) {
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT) || !OpenClipboard(owner)) return NULL;
    char *out = NULL;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    const wchar_t *ws = h ? (const wchar_t *)GlobalLock(h) : NULL;
    if (ws) {
        int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, NULL, 0, NULL, NULL);
        if (n > 0 && (out = (char *)malloc((size_t)n)) != NULL) WideCharToMultiByte(CP_UTF8, 0, ws, -1, out, n, NULL, NULL);
        GlobalUnlock(h);
    }
    CloseClipboard();
    return out;
}

static void clipboard_set(HWND owner, const char *u8) {
    int n = MultiByteToWideChar(CP_UTF8, 0, u8, -1, NULL, 0);
    if (n <= 0) return;
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (size_t)n * sizeof(wchar_t));
    if (!g) return;
    wchar_t *ws = (wchar_t *)GlobalLock(g);
    if (!ws) { GlobalFree(g); return; }
    MultiByteToWideChar(CP_UTF8, 0, u8, -1, ws, n);
    GlobalUnlock(g);
    if (!OpenClipboard(owner)) { GlobalFree(g); return; }
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, g)) GlobalFree(g);   /* (taken by the system once set) */
    CloseClipboard();
}

/* Ctrl+C/X/V/A and Shift+Insert, Ctrl+Insert, Shift+Delete while the address bar has the keys. */
static bool url_edit_key_mods(Win *w, WPARAM key, bool ctrl, bool shift);
static bool url_edit_key(Win *w, WPARAM key) {
    if (GetKeyState(VK_MENU) < 0) return false;
    return url_edit_key_mods(w, key, GetKeyState(VK_CONTROL) < 0, GetKeyState(VK_SHIFT) < 0);
}
static bool url_edit_key_mods(Win *w, WPARAM key, bool ctrl, bool shift) {
    if ((ctrl && !shift && key == 'V') || (shift && !ctrl && key == VK_INSERT)) {
        char *t = clipboard_text(w->wnd);
        if (t) { edit_to_ui(w, "paste", t); free(t); }
        return true;
    }
    if ((ctrl && !shift && key == 'C') || (ctrl && !shift && key == VK_INSERT)) { edit_to_ui(w, "copy", NULL); return true; }
    if ((ctrl && !shift && key == 'X') || (shift && !ctrl && key == VK_DELETE)) { edit_to_ui(w, "cut", NULL); return true; }
    if (ctrl && !shift && key == 'A') { edit_to_ui(w, "selall", NULL); return true; }
    return false;
}

/* The keys to the UI page's address bar, its text selected (Ctrl+L, a new tab). */
static void focus_url(Win *w) {
    w->fu++;
    w->kb_ui = true;
    update_chrome(w);
}

/* The keys back to the page (a click on it, a URL gone to). */
static void keys_to_page(Win *w) {
    if (!w->kb_ui) return;
    w->kb_ui = false;
    update_chrome(w);
}

/* A tab the UI page dragged out of its strip, let go at screen point sp: onto another window's
 * strip (at its end), or anywhere else into a window of its own (a window it is alone in moves). */
static void drop_out(int wi, int ti, POINT sp) {
    if (ti < 0 || ti >= MAX_TABS || !g_tabs[ti].used || g_tabs[ti].ui || g_tabs[ti].win != wi) return;
    HWND under = WindowFromPoint(sp);
    int target = under ? win_of_hwnd(GetAncestor(under, GA_ROOT)) : -1;
    if (target >= 0 && target != wi) {
        POINT cp = sp;
        ScreenToClient(g_wins[target].wnd, &cp);
        if (cp.y >= 0 && cp.y < CONTENT_Y) {
            move_tab(ti, target, g_wins[target].n);
            g_focus = target;
            return;
        }
    }
    Win *src = &g_wins[wi];
    if (src->n == 1) {
        SetWindowPos(src->wnd, NULL, sp.x - 80, sp.y - 14, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
        return;
    }
    detach_tab(ti, sp.x - 80, sp.y - 14);
}

static void mouse_down(int wi, int x, int y, uint32_t button) {
    Win *w = &g_wins[wi];
    if (in_ui(w, y)) {
        w->ui_pressed = true;
        SetCapture(w->wnd);
        mouse_to_ui(w, UT_MOUSE_DOWN, x, y, button);
        return;
    }
    keys_to_page(w);
    w->pressed = true;
    SetCapture(w->wnd);
    mouse_to_page(w, UT_MOUSE_DOWN, x, y, button);
}

static bool g_ui_hover[MAX_WINS];   /* (the mouse was last over the UI page, not the content) */

/* A page newly under a mouse that has not moved (a new tab process, the
 * loading screen gone, another tab chosen): told where it is, as a move, so
 * what is under it hovers without waiting for the next move (Chrome does
 * the same).  Once per page shown. */
static void pointer_refresh(Win *w) {
    if (!w->used || !w->ptr_in || w->pressed || w->ui_pressed) return;
    Tab *t = active_tab(w);
    bool page = !w->full && t && t->started && !t->ui && w->ptr_y >= CONTENT_Y;
    uint64_t key = page ? ((uint64_t)t->id << 1) | 1 : 0;
    if (key == w->ptr_key) return;
    w->ptr_key = key;
    if (!page) return;
    int wi = (int)(w - g_wins);
    if (g_ui_hover[wi]) { g_ui_hover[wi] = false; mouse_to_ui(w, UT_MOUSE_MOVE, -10000, -10000, 0); }
    w->last_mx = w->last_my = -100000;   /* (sent even where the last page had it) */
    mouse_to_page(w, UT_MOUSE_MOVE, w->ptr_x, w->ptr_y, 0);
}

static void mouse_move(int wi, int x, int y) {
    Win *w = &g_wins[wi];
    w->ptr_in = true; w->ptr_x = x; w->ptr_y = y;
    if (w->ui_pressed) { mouse_to_ui(w, UT_MOUSE_MOVE, x, y, 0); return; }
    if (w->pressed) { mouse_to_page(w, UT_MOUSE_MOVE, x, y, 0); return; }
    if (in_ui(w, y)) {
        g_ui_hover[wi] = true;
        mouse_to_ui(w, UT_MOUSE_MOVE, x, y, 0);
        return;
    }
    if (g_ui_hover[wi]) {
        /* (off the UI page: its hover ends) */
        g_ui_hover[wi] = false;
        mouse_to_ui(w, UT_MOUSE_MOVE, -10000, -10000, 0);
    }
    mouse_to_page(w, UT_MOUSE_MOVE, x, y, 0);
}

static void mouse_up(int wi, int x, int y, uint32_t button) {
    Win *w = &g_wins[wi];
    if (w->ui_pressed) {
        w->ui_pressed = false;
        ReleaseCapture();
        int ti = w->drag_key;
        bool out = ti >= 0 && (y < -30 || y > CONTENT_Y + 30 || x < -30 || x > w->cw + 30);
        if (out) {
            /* (the UI page drops its drag; the tab goes where it was let go) */
            w->drag_key = -1;
            w->dc = true;
            w->chrome = 0;
            update_chrome(w);
        }
        mouse_to_ui(w, UT_MOUSE_UP, x, y, button);
        if (out) {
            POINT sp = { x, y };
            ClientToScreen(w->wnd, &sp);
            drop_out(wi, ti, sp);
        }
        return;
    }
    if (w->pressed) {
        w->pressed = false;
        ReleaseCapture();
        mouse_to_page(w, UT_MOUSE_UP, x, y, button);
    }
}

/* The active tab back (d -1) or forward (+1) one entry in its history.  A tab showing a page not in it yet
 * (a new tab's first address, about:blank) goes back to the entry it is at. */
static void hist_go(Win *w, int d) {
    Tab *t = active_tab(w);
    if (!t || !t->hist_n) return;
    int to = t->hist_at + d;
    if (d < 0 && strcmp(t->url, t->hist[t->hist_at])) to = t->hist_at;
    if (to < 0 || to >= t->hist_n) return;
    t->hist_at = to;
    g_hist_moving = true;
    navigate(t, t->hist[to]);
    g_hist_moving = false;
    update_chrome(w);
}

static bool shortcut(int wi, WPARAM key) {
    Win *w = &g_wins[wi];
    bool ctrl = GetKeyState(VK_CONTROL) < 0;
    if (ctrl && key == 'T') { open_tab_in(wi, "about:blank"); focus_url(w); return true; }
    if (ctrl && key == 'N') {
        int nw = new_window(CW_USEDEFAULT, CW_USEDEFAULT, w->cw, w->ch);
        if (nw >= 0) { open_tab_in(nw, "about:blank"); focus_url(&g_wins[nw]); }
        return true;
    }
    if (ctrl && key == 'W') { close_tab(wi, w->active); return true; }
    if (ctrl && key == 'L') { focus_url(w); return true; }
    if (ctrl && key == VK_TAB && w->n) { select_tab(w, (w->active + 1) % w->n); return true; }
    if ((ctrl && key == 'R') || key == VK_F5) { Tab *t = active_tab(w); if (t && !blank_tab(t)) navigate(t, t->url); return true; }
    if (key == VK_BROWSER_BACK) { hist_go(w, -1); return true; }
    if (key == VK_BROWSER_FORWARD) { hist_go(w, 1); return true; }
    return false;
}

/* What the UI page asks for (its __cyberUi): tabs selected, closed, opened, moved; a URL gone to;
 * the window minimized, maximized, closed; where its strip may not be dragged by. */
static void ui_command(int wi, const char *cmd) {
    if (wi < 0 || wi >= MAX_WINS || !g_wins[wi].used) return;
    Win *w = &g_wins[wi];
    int k = -1, pos = -1;
    /* (a tab key: a tab of this window's, its place in the strip) */
    #define TAB_POS(key) ({ int p_ = -1; for (int i_ = 0; i_ < w->n; i_++) if (w->order[i_] == (key)) p_ = i_; p_; })
    if (!strcmp(cmd, "ready")) { w->chrome = 0; update_chrome(w); return; }
    if (sscanf(cmd, "sel %d", &k) == 1) { int p = TAB_POS(k); if (p >= 0 && p != w->active) select_tab(w, p); return; }
    if (sscanf(cmd, "close %d", &k) == 1) { int p = TAB_POS(k); if (p >= 0) close_tab(wi, p); return; }
    if (!strcmp(cmd, "new")) { open_tab_in(wi, "about:blank"); focus_url(w); return; }
    if (!strncmp(cmd, "go ", 3)) {
        char url[PROTO_URL_MAX + 16];
        typed_url(cmd + 3, url, sizeof(url));
        if (strlen(url) > PROTO_URL_MAX) return;
        Tab *t = active_tab(w);
        w->kb_ui = false;
        if (!t) open_tab_in(wi, url);
        else navigate(t, url);
        update_chrome(w);
        return;
    }
    if (!strcmp(cmd, "reload")) { Tab *t = active_tab(w); if (t && !blank_tab(t)) navigate(t, t->url); return; }
    if (!strcmp(cmd, "back")) { hist_go(w, -1); return; }
    if (!strcmp(cmd, "fwd")) { hist_go(w, 1); return; }
    if (!strcmp(cmd, "min")) { ShowWindow(w->wnd, SW_MINIMIZE); return; }
    if (!strcmp(cmd, "max")) { ShowWindow(w->wnd, IsZoomed(w->wnd) ? SW_RESTORE : SW_MAXIMIZE); return; }
    if (!strcmp(cmd, "quit")) { PostMessageW(w->wnd, WM_CLOSE, 0, 0); return; }
    if (!strncmp(cmd, "clip ", 5)) { clipboard_set(w->wnd, cmd + 5); return; }
    if (sscanf(cmd, "focus %d", &k) == 1) { if (w->kb_ui != (k != 0)) { w->kb_ui = k != 0; w->chrome = 0; update_chrome(w); } return; }
    if (sscanf(cmd, "drag %d", &k) == 1) { if (TAB_POS(k) >= 0) w->drag_key = k; return; }
    if (sscanf(cmd, "drop %d %d", &k, &pos) == 2) {
        w->drag_key = -1;
        int p = TAB_POS(k);
        if (p < 0 || pos < 0 || pos == p) return;
        remove_tab(k);
        insert_tab(wi, k, pos);
        update_chrome(w);
        return;
    }
    if (!strncmp(cmd, "nodrag", 6)) {
        const char *s = cmd + 6;
        int n = 0;
        while (*s && n < MAX_NODRAG) {
            int x, y, rw, rh, used = 0;
            while (*s == ' ' || *s == '|') s++;
            if (sscanf(s, "%d %d %d %d%n", &x, &y, &rw, &rh, &used) != 4 || used <= 0) break;
            w->nodrag[n++] = (RECT){ x, y, x + rw, y + rh };
            s += used;
        }
        w->nnodrag = n;
        return;
    }
    #undef TAB_POS
    ui_log("[ui] the UI page asked for what isn't: %.80s", cmd);
}

/* Where the frameless window is a frame: its edges resize it, its strip (but where the UI page
 * has something to press) drags it, as a title bar would. */
static LRESULT hit_test(Win *w, int sx, int sy) {
    POINT p = { sx, sy };
    ScreenToClient(w->wnd, &p);
    if (!IsZoomed(w->wnd)) {
        bool l = p.x < RESIZE_EDGE, r = p.x >= w->cw - RESIZE_EDGE, t = p.y < RESIZE_EDGE, b = p.y >= w->ch - RESIZE_EDGE;
        if (t && l) return HTTOPLEFT;
        if (t && r) return HTTOPRIGHT;
        if (b && l) return HTBOTTOMLEFT;
        if (b && r) return HTBOTTOMRIGHT;
        if (l) return HTLEFT;
        if (r) return HTRIGHT;
        if (t) return HTTOP;
        if (b) return HTBOTTOM;
    }
    if (p.y >= 0 && p.y < CONTENT_Y) {
        for (int i = 0; i < w->nnodrag; i++)
            if (PtInRect(&w->nodrag[i], p)) return HTCLIENT;
        return HTCAPTION;
    }
    return HTCLIENT;
}

static LRESULT CALLBACK wnd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    int wi = win_of_hwnd(h);
    if (wi < 0) {
        if (msg == WM_NCCALCSIZE && wp) return 0;
        return DefWindowProcW(h, msg, wp, lp);
    }
    Win *w = &g_wins[wi];
    switch (msg) {
    case WM_CYBER_LINK_MENU:
        link_menu_show(wi);
        return 0;
    case WM_NCCALCSIZE:
        /* No frame: the whole window is the client, but for the part a maximized window has
         * off the screen. */
        if (wp) {
            NCCALCSIZE_PARAMS *np = (NCCALCSIZE_PARAMS *)lp;
            if (IsZoomed(h)) {
                int fx = GetSystemMetrics(SM_CXFRAME) + GetSystemMetrics(SM_CXPADDEDBORDER);
                int fy = GetSystemMetrics(SM_CYFRAME) + GetSystemMetrics(SM_CXPADDEDBORDER);
                np->rgrc[0].left += fx;
                np->rgrc[0].right -= fx;
                np->rgrc[0].top += fy;
                np->rgrc[0].bottom -= fy;
            }
            return 0;
        }
        break;
    case WM_NCACTIVATE:
        /* (no frame to draw active or not) */
        return DefWindowProcW(h, msg, wp, -1);
    case WM_NCHITTEST:
        return hit_test(w, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
    case WM_PAINT:
        ValidateRect(h, NULL);
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(wp) != WA_INACTIVE) g_focus = wi;
        window_outline(h, LOWORD(wp) != WA_INACTIVE, false);
        break;
    case WM_TIMER:
        drain_all();            /* also during Windows' move and resize loops */
        restart_hung_tabs();
        {
            Tab *at = active_tab(w);
            /* (a hold given up after 10 s: the new page shows what it has, or the loading screen) */
            if (at && at->hold_id && ui_now_ms() - at->hold_ms > 10000.0) { hold_drop(at); show_content(w); }
        }
        return 0;
    case WM_SIZE:
        w->cw = LOWORD(lp);
        w->ch = HIWORD(lp);
        w->maxed = wp == SIZE_MAXIMIZED;
        if (w->ui) MoveWindow(w->ui, 0, 0, ui_w(w), ui_h(w), FALSE);
        if (w->content) MoveWindow(w->content, 0, CONTENT_Y, content_w(w), content_h(w), FALSE);
        for (int i = 0; i < w->n; i++) resize_tab(&g_tabs[w->order[i]]);
        if (ui_tab(w)) resize_tab(ui_tab(w));
        update_chrome(w);
        return 0;
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN:
        mouse_down(wi, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), msg == WM_LBUTTONDOWN ? 0 : msg == WM_MBUTTONDOWN ? 1 : 2);
        return 0;
    case WM_MOUSEMOVE:
        mouse_move(wi, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        return 0;
    case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP:
        mouse_up(wi, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), msg == WM_LBUTTONUP ? 0 : msg == WM_MBUTTONUP ? 1 : 2);
        return 0;
    case WM_CAPTURECHANGED:
        if (w->ui_pressed && (HWND)lp != w->wnd) {
            w->ui_pressed = false;
            w->drag_key = -1;
            mouse_to_ui(w, UT_MOUSE_UP, w->last_mx, w->last_my, 0);
        }
        if (w->pressed && (HWND)lp != w->wnd) {
            /* (the press taken from us: let go where the mouse was last) */
            w->pressed = false;
            mouse_to_page(w, UT_MOUSE_UP, w->last_mx, w->last_my, 0);
        }
        return 0;
    case WM_MOUSEWHEEL:
    {
        POINT at = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(w->wnd, &at);
        if (in_ui(w, at.y)) return 0;
        smooth_scroll(w, -GET_WHEEL_DELTA_WPARAM(wp) * 100 / WHEEL_DELTA, at.x, at.y - CONTENT_Y);
        return 0;
    }
    case WM_SYSKEYDOWN:
        /* (Alt+Left, Alt+Right: back, forward; other Alt keys to the system, as before) */
        if (wp == VK_LEFT || wp == VK_RIGHT) { hist_go(w, wp == VK_LEFT ? -1 : 1); return 0; }
        break;
    case WM_XBUTTONUP:
        /* (a mouse's back and forward buttons) */
        hist_go(w, GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? -1 : 1);
        return TRUE;
    case WM_KEYDOWN:
        if (shortcut(wi, wp)) return 0;
        if (w->kb_ui && url_edit_key(w, wp)) return 0;
        if (w->kb_ui) { const char *name = key_name(wp); if (name) key_to_ui(w, UT_KEY_DOWN, name); return 0; }
        key_down(w, wp);
        return 0;
    case WM_KEYUP: {
        const char *name = key_name(wp);
        if (name && w->kb_ui) key_to_ui(w, UT_KEY_UP, name);
        else if (name) key_to_page(w, UT_KEY_UP, name, 0);
        return 0;
    }
    case WM_CHAR:
        if (w->kb_ui) {
            if (wp < 0x20 || wp == 0x7f) return 0;
            wchar_t wc[2] = { (wchar_t)wp, 0 };
            char u8[8];
            if (WideCharToMultiByte(CP_UTF8, 0, wc, -1, u8, sizeof(u8), NULL, NULL)) key_to_ui(w, UT_KEY_CHAR, u8);
            return 0;
        }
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
    /* (as WM_CHAR, so the text goes where the keys go: the address bar while it has the focus) */
    if (!strncmp(g_cmd, "type ", 5)) { for (const char *c = g_cmd + 5; *c; c++) SendMessageW(w->wnd, WM_CHAR, (WPARAM)(unsigned char)*c, 1); return true; }
    /* (as the keyboard would: key down and up posted to the window, the message loop
     * translating the down into its WM_CHAR; \b Backspace, \d Delete, \l and \r the
     * arrows left and right, \h Home, \e End, \s a space) */
    /* (the clipboard's text: clipset puts it there, clipget logs it) */
    if (!strncmp(g_cmd, "clipset ", 8)) { clipboard_set(w->wnd, g_cmd + 8); return true; }
    if (!strcmp(g_cmd, "clipget")) { char *t = clipboard_text(w->wnd); ui_log("[script] clipboard: %s", t ? t : "(none)"); free(t); return true; }
    if (!strncmp(g_cmd, "keys ", 5)) {
        for (const char *c = g_cmd + 5; *c; c++) {
            WPARAM vk = 0;
            /* (\+ and \-: Shift held down and let go, around what it selects) */
            if (c[0] == '\\' && (c[1] == '+' || c[1] == '-')) {
                PostMessageW(w->wnd, c[1] == '+' ? WM_KEYDOWN : WM_KEYUP, VK_SHIFT, c[1] == '+' ? 1 : 0xC0000001);
                c++;
                continue;
            }
            /* (\^x: x with Ctrl held, for the address bar's edit keys) */
            if (c[0] == '\\' && c[1] == '^' && c[2]) {
                WPARAM k2 = (WPARAM)(VkKeyScanA((char)toupper((unsigned char)c[2])) & 0xff);
                if (w->kb_ui) url_edit_key_mods(w, k2, true, false);
                c += 2;
                continue;
            }
            if (c[0] == '\\' && c[1]) {
                const char *esc = "bdlrhesnt", *at = strchr(esc, c[1]);
                static const WPARAM vks[] = { VK_BACK, VK_DELETE, VK_LEFT, VK_RIGHT, VK_HOME, VK_END, VK_SPACE, VK_RETURN, VK_ESCAPE };
                if (at) { vk = vks[at - esc]; c++; }
            }
            if (!vk) vk = (WPARAM)(VkKeyScanA(*c) & 0xff);
            PostMessageW(w->wnd, WM_KEYDOWN, vk, 1);
            PostMessageW(w->wnd, WM_KEYUP, vk, 0xC0000001);
        }
        return true;
    }
    if (sscanf(g_cmd, "click %d %d", &a, &b) == 2) { UtPoint p = { a, b }; send_active(w, UT_CLICK, &p, sizeof(p)); return true; }
    /* (the window's own mouse messages at x,y of its client area: the UI page's strip as a mouse
     * reaches it, through wnd_proc) */
    if (sscanf(g_cmd, "wclick %d %d", &a, &b) == 2) {
        SendMessageW(w->wnd, WM_MOUSEMOVE, 0, MAKELPARAM(a, b));
        SendMessageW(w->wnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(a, b));
        SendMessageW(w->wnd, WM_LBUTTONUP, 0, MAKELPARAM(a, b));
        return true;
    }
    if (sscanf(g_cmd, "wrclick %d %d", &a, &b) == 2) {   /* (a right-click, window coordinates) */
        SendMessageW(w->wnd, WM_MOUSEMOVE, 0, MAKELPARAM(a, b));
        SendMessageW(w->wnd, WM_RBUTTONDOWN, MK_RBUTTON, MAKELPARAM(a, b));
        SendMessageW(w->wnd, WM_RBUTTONUP, 0, MAKELPARAM(a, b));
        return true;
    }
    if (sscanf(g_cmd, "wmove %d %d", &a, &b) == 2) { SendMessageW(w->wnd, WM_MOUSEMOVE, 0, MAKELPARAM(a, b)); return true; }
    {
        int c_, d_;
        if (sscanf(g_cmd, "wdrag %d %d %d %d", &a, &b, &c_, &d_) == 4) {
            SendMessageW(w->wnd, WM_MOUSEMOVE, 0, MAKELPARAM(a, b));
            SendMessageW(w->wnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(a, b));
            for (int k = 1; k <= 12; k++) {
                int x_ = a + (c_ - a) * k / 12, y_ = b + (d_ - b) * k / 12;
                SendMessageW(w->wnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(x_, y_));
                drain_all();
                Sleep(16);
            }
            SendMessageW(w->wnd, WM_LBUTTONUP, 0, MAKELPARAM(c_, d_));
            return true;
        }
    }
    /* (what Windows would be told a press at x,y of the client area is: caption, a resize edge, client) */
    if (sscanf(g_cmd, "hit %d %d", &a, &b) == 2) {
        POINT pt_ = { a, b };
        ClientToScreen(w->wnd, &pt_);
        ui_log("[script] hit %d %d: %ld", a, b, (long)hit_test(w, pt_.x, pt_.y));
        return true;
    }
    /* (the mouse moved to x,y of the page, no button: a script's pointer moves, a drag's trail) */
    if (sscanf(g_cmd, "move %d %d", &a, &b) == 2) { w->ptr_in = true; w->ptr_x = a; w->ptr_y = b + CONTENT_Y; mouse_to_page(w, UT_MOUSE_MOVE, a, b + CONTENT_Y, 0); return true; }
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
        /* The active tab dropped out of its strip, as the UI page's drag does: below the window
         * (dragout: a window of its own) or on window a's strip (dragto). */
        if (!t || (g_cmd[4] == 't' && (a < 0 || a >= MAX_WINS || !g_wins[a].used))) return true;
        POINT to;
        if (g_cmd[4] == 'o') {
            RECT r;
            GetWindowRect(w->wnd, &r);
            to.x = r.left + 200;
            to.y = r.bottom + 150;
        } else {
            to.x = g_wins[a].cw - 300;
            to.y = STRIP_H / 2;
            ClientToScreen(g_wins[a].wnd, &to);
        }
        HWND above = g_cmd[4] == 't' ? g_wins[a].wnd : NULL;
        UINT keep = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE;
        if (above) SetWindowPos(above, HWND_TOPMOST, 0, 0, 0, 0, keep);
        drop_out(g_focus, (int)(t - g_tabs), to);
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
        SetWindowPos(w->wnd, NULL, 0, 0, a, b, SWP_NOMOVE | SWP_NOZORDER);   /* (no frame: the window is its client) */
        return true;
    }
    /* viewport W H: the window sized for content of W x H pixels. */
    if (sscanf(g_cmd, "viewport %d %d", &a, &b) == 2) {
        SetWindowPos(w->wnd, NULL, 0, 0, a, b + CONTENT_Y, SWP_NOMOVE | SWP_NOZORDER);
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

    WNDCLASSW wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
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
    if (g_wins[g_focus].n == 0 && !g_script) { open_tab_in(g_focus, "about:blank"); focus_url(&g_wins[g_focus]); }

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
        if (smooth_step()) timeout = g_box_running ? 1 : 4;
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
