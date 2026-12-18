#ifndef PAGE_ENGINE_H
#define PAGE_ENGINE_H

/* The page engine: loads a page into the JS realm, runs its event loop, and
 * lays it out into frames (a layout and its display list).
 *
 * The engine's state is per process: a process holds one page
 * (SANDBOX_DESIGN.md), so these functions act on that page.  The harness in
 * cyberbrowser_main.c drives them to load a page, wait until it settles and
 * save a screenshot; a tab process drives the same calls from its own loop. */

#include <stdbool.h>
#include "quickjs.h"
#include "html_dom.h"
#include "css_layout.h"
#include "display_list.h"
#include "image_cache.h"

typedef struct PageHooks {
    /* A milestone of the load ("scripts done"); may be NULL. */
    void (*mark)(const char *what);
    /* The page's scripts have run and its load events fired, before its
     * images are requested and it settles; may be NULL. */
    void (*loaded)(void);
} PageHooks;

/* The JS runtime and context and the browser APIs (hooks may be NULL). */
/* The first document's GET started now, on a thread, while the engine is set up (tab_main.c); the load takes
 * its answer if it is for the same URL.  CYBER_EARLY_DOC=0: none. */
extern void (*page_early_idle)(unsigned waited_ms);
void page_prefetch_document(const char *url);
bool page_engine_init(const PageHooks *hooks);
/* Index the system fonts: before any script runs, since layout queries
 * from scripts measure text. */
void page_engine_load_fonts(void);
JSContextHandle page_engine_context(void);
/* At the end of a successful run: stop the GC thread and leave the heap to
 * the OS (CYBER_FULL_CLEANUP=1: free everything, as page_engine_cleanup). */
void page_engine_finish(void);
void page_engine_cleanup(void);

/* One event-loop drain: due timers, scheduler tasks and promise jobs, until
 * nothing is due; with `wait`, also wait (bounded) for timers due soon and
 * for fetches in flight.  True if anything ran. */
bool page_pump(bool wait);

/* Make `url` the page's URL (window.location, the base of relative URLs),
 * create the image cache and enable script-inserted scripts. */
/* The next start page is a form's POST to its URL: msg a TuNavPost message (proto.h, UT_NAV_POST). */
void page_set_navigation_post(const uint8_t *msg, uint32_t len);
void page_prepare(const char *url);
/* Fetch the page, parse it, run its scripts, dispatch DOMContentLoaded and
 * load, and upgrade its custom elements.  False if it couldn't be fetched. */
bool page_load(void);
/* Called while page_load streams the page in, after each part is parsed (and
 * its scripts run): the embedder may paint what is there so far, with
 * page_request_layout and page_turn(false, ...).  NULL: not called. */
void page_set_load_progress(void (*fn)(void));
/* Free the page's document, frame and image cache. */
void page_close(void);

ImageCache *page_image_cache(void);
/* The document as a string of HTML (malloc'd), or NULL. */
char *page_serialize(void);

/* A laid-out document and its display list. */
typedef struct PageFrame {
    bool valid;
    LayoutContext layout;
    DisplayList dl;
} PageFrame;

/* Lay out `doc` at width x height and build its display list; `doc` must
 * outlive the frame. */
void page_frame_build(PageFrame *f, HtmlDocument *doc, ImageCache *images, int width, int height);
void page_frame_free(PageFrame *f);

/* The frame of the page's current document (rebuilt by page_turn). */
PageFrame *page_frame(void);

/* One turn of the loaded page: run due work (unless !run_timers; with
 * `wait`, as page_pump), deliver finished images, and if the DOM changed,
 * rebuild the document and its frame at width x height. */
typedef struct PageTurn {
    bool had_timers;
    bool had_images;
    bool new_frame;     /* page_frame() was rebuilt */
} PageTurn;
void page_turn(bool run_timers, bool wait, int width, int height, PageTurn *out);
/* Lay the page out again at the next turn (the viewport changed). */
void page_request_layout(void);
/* The element under (x, y) of the current frame, in document coordinates
 * (a JS value), or JS_NULL. */
GCValue page_element_at(double x, double y);
/* The title of the current document (its first <title>), or NULL. */
const char *page_title(void);
const char *page_url(void);
/* A wheel at (x, y) of the viewport: its event, then what it scrolls.  The
 * boxes that take a wheel: x0, y0, x1, y1 of the page, up to max. */
void page_wheel(double x, double y, int dy);
/* (a browser's tab: animations that loop for ever get frames as the page can afford them) */
void page_set_anim_throttle(bool on);
/* (a browser's tab: transform and opacity animations that loop for ever run in
 * the GPU process, css_layout_comp_target; page_comp_layout: the layout they are in) */
void page_set_comp_anims(bool on);
struct LayoutContext *page_comp_layout(void);
/* (in the load progress hook: called between the page's tasks, where the
 * user's input may be given to it; false inside a script's wait) */
bool page_load_input_ok(void);
/* The user's input came now (no such animation frame for a while). */
void page_note_input(void);
uint32_t page_wheel_boxes(int32_t (*out)[4], uint32_t max);
/* How far the page's boxes go down, painted or not. */
uint32_t page_content_height(void);
/* The viewport's scroll, as the page's scripts see it. */
uint32_t page_viewport_scroll(void);
void page_viewport_scroll_to(uint32_t y);
/* A DOM change is waiting to be laid out. */
bool page_needs_layout(void);
/* The page can be painted the first time: its stylesheets are here and
 * the <body> has something to show. */
bool page_first_paint_ready(void);
/* The document is parsed and its deferred scripts have run (DOMContentLoaded's turn). */
bool page_parsed(void);
/* A rendering opportunity while the page loads (between parser scripts). */
void page_rendering_opportunity(void);
/* The window's size for scripts (innerWidth, ...) and layout queries: the
 * size page_turn lays out at.  A change fires "resize". */
void page_set_viewport(int width, int height);
/* Off: page_turn lays nothing out (a hidden tab); on again: the pending layout runs. */
void page_set_rendering(bool on);
/* Ready the engine for another document in this process (after
 * page_engine_init and a page_load): page_prepare and page_load follow. */
bool page_engine_reset(void);
/* The URL the next page_engine_reset is for (the engine snapshot is kept for
 * one origin: CYBER_SNAPSHOT=0 turns it off). */
void page_engine_set_next_url(const char *url);
/* Nothing in flight that time passing would overtake (so an idle wait can be skipped). */
bool page_virtual_time_idle(void);
/* Changes with every DOM mutation. */
uint64_t page_dom_version(void);
/* On (the default): building a frame waits (up to 1.5 s) for the images it
 * started loading, for a complete one-shot picture.  Off: frames are built
 * without waiting, and images that arrive later request a layout. */
void page_set_frame_image_wait(bool on);
/* The frames page_turn has built, and their cost: wall clock and this
 * thread's CPU, in ms (mirror update, layout and display list). */
void page_frame_stats(unsigned *frames, double *wall_ms, double *cpu_ms);
/* Playing videos' new frames into the image cache: true if the frame needs
 * a repaint (no layout).  An embedder that calls this shows video at its
 * frame rate; one that doesn't gets a layout every 500 ms instead. */
bool page_refresh_videos(void);
/* A video is playing: the next frame is due soon. */
bool page_video_playing(void);
/* Nothing ran in the last turn: wait for a fetch or an image to make
 * progress, or (with virtual time, nothing in flight) move the page clock
 * to the next timer or to the end of the quiet window that started at page
 * time `quiet_from` (quiet_ms 0: 100 ms ahead), whichever is first.  The
 * clock is read only in that last case: each read moves CYBER_DET_TIME's. */
void page_wait_for_work(unsigned long long quiet_from, unsigned long long quiet_ms);

#endif
