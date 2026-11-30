/* Layout metrics for scripts: offsetWidth, clientWidth, getBoundingClientRect, ... */
#ifndef LAYOUT_API_H
#define LAYOUT_API_H

#include <stdint.h>
#include <stdbool.h>
#include <stdint.h>
#include "quickjs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Border box of an element in page coordinates, from the cached layout.
 * Returns false (all zeros) when the element has no box: not connected,
 * display:none itself or through an ancestor, or not an element. */
typedef struct {
    double x, y, width, height;
    double border_top, border_right, border_bottom, border_left;
    bool inline_level;
} LayoutQueryBox;

bool layout_query_element_box(JSContextHandle ctx, GCValue element, LayoutQueryBox *out);

/* The element's client rects (getClientRects) from the cached layout, up to
 * max as x, y, width, height: one per line an inline element is on, else
 * its border box; none without a box. */
int layout_query_text_rects(JSContextHandle ctx, uint32_t id, size_t a, size_t b, double (*out)[4], int max);
int layout_query_client_rects(JSContextHandle ctx, GCValue element, double (*out)[4], int max);

/* A box or viewport (a document) has scrolled: its scroll event, then its
 * scrollend, at the next rendering opportunities (the tick). */
void layout_scroll_queue(JSContextHandle ctx, uint32_t id);
/* An element's inline style gains a transition: what it was in the last layout
 * is its before-change style (the transition's own change comes with it). */
void layout_query_anim_seed(uint32_t id);
/* A box's size in the last layout, with nothing laid out for it; false if none. */
bool layout_query_box_size(uint32_t id, double *w, double *h);
void layout_api_run(JSContextHandle ctx);
/* The rectangles that clip the element (l, t, r, b, client coordinates): its
 * containing chain's boxes with overflow, up to stop or the viewport. */
int layout_query_clip_rects(JSContextHandle ctx, GCValue element, uint32_t stop, double (*out)[4], int cap);
bool layout_query_valid(void);
/* The zoom in force on the element's box. */
double layout_query_zoom(uint32_t id);
/* Its style names a transition or animation. */
bool layout_query_has_anim_spec(uint32_t id);
/* The element is rendered in the query layout's document (and it is that document's). */
bool layout_query_rendered(uint32_t id);
/* Its content box there, whole pixels (false without a box). */
bool layout_query_content_size(uint32_t id, double *w, double *h);
int layout_scroll_tick(JSContextHandle ctx);
void layout_scroll_reset(void);
/* Scroll snap, content-visibility and scroll-initial-target, when a page has
 * them and something changed (platform_api.js, __cyberRenderTick). */
int layout_render_tick(JSContextHandle ctx);
bool layout_render_tick_pending(void);

/* The element's used font size in px from the cached layout (computed
 * values for getComputedStyle when only a relative declaration is known). */
bool layout_query_font_size(JSContextHandle ctx, GCValue element, double *px);

/* For getComputedStyle: the element's cascaded declarations
 * (css_layout_element_cascade) from a layout that styled it, even inside a
 * display:none subtree, and its used box when it is rendered.  False when
 * the element has no style (not connected, not an element). */
typedef struct {
    bool rendered;
    double content_width, content_height;
    double margin[4], padding[4], border[4];   /* top right bottom left */
    double font_size;
    const char *display;    /* the layout's display (the default of an element that declares none) */
    int writing_mode;   /* its writing mode and direction: what logical names mean */
    bool rtl;
} LayoutQueryUsed;
typedef void (*LayoutCascadeFn)(void *ud, const char *prop, const char *value, bool important);
/* A highlight pseudo-element's name (selection, highlight(x), ...) as a pseudo code (20 and up). */
int layout_highlight_code(const char *name);
/* (LayoutQueryUsed: known before the cascade is walked) */
bool layout_query_cascade(JSContextHandle ctx, GCValue element, LayoutCascadeFn fn, void *ud, LayoutQueryUsed *used);
/* The used value of its top, right, bottom or left (0 to 3) that anchor() gave. */
bool layout_query_anchor_inset(uint32_t id, int side, double *out);
/* A grid container's used track sizes; how many, -1 when it isn't one laid out. */
int layout_query_grid_lead(uint32_t id, bool rows);
int layout_query_grid_tracks(uint32_t id, bool rows, double *out, int cap);
/* A positioned box's used inset (top, right, bottom, left), for its resolved
 * value: side_auto, its specified value is auto; opp_auto, the opposite one's. */
void layout_query_flush(JSContextHandle ctx);
/* Element.matchContainer: whether the element's containers match the query. */
bool layout_query_container_match(JSContextHandle ctx, GCValue element, const char *query);
const char *layout_query_anim_spec(uint32_t id);
int layout_query_anim_elements(uint32_t *out, int cap);
int layout_query_box_count(void);
bool layout_query_used_inset(uint32_t id, int side, bool side_auto, bool opp_auto, double *out);
/* The same of its pseudo-element ps (css_layout_pseudo_decls). */
bool layout_query_pseudo_cascade(JSContextHandle ctx, GCValue element, int ps, LayoutCascadeFn fn, void *ud);
/* The computed value of custom property name on the element (malloc'd), or NULL. */
char *layout_query_custom(JSContextHandle ctx, GCValue element, const char *name);

/* offsetWidth/Height/Top/Left, offsetParent, clientWidth/Height/Top/Left,
 * scrollWidth/Height, scrollTop/Left on Element.prototype. */
void layout_api_install(JSContextHandle ctx, GCValue element_proto);

/* Forced layouts run / queries answered since start (diagnostics, tests). */
/* Forced layouts avoided: changes since the cached one could not alter a box. */
uint64_t layout_api_kept(void);
/* Of the forced layouts, those for a query inside a region a change altered. */
uint64_t layout_api_region_layouts(void);
void layout_api_stats(uint64_t *queries, uint64_t *layouts, uint64_t *layout_ms);
/* The calling thread's CPU time in forced layouts (layout_ms is wall time). */
uint64_t layout_api_cpu_ms(void);
/* Anchors whose own style a query restyled on demand and found as before. */
uint64_t layout_api_ondemand_kept(void);
/* Queries answered from the cached layout without re-serializing. */
uint64_t layout_api_cheap_hits(void);
/* Layouts that styled display:none subtrees too, for a computed-style query
 * inside one. */
uint64_t layout_api_style_all_layouts(void);

/* Drop the cached layout (the next query lays out again). */
void layout_api_invalidate(void);
/* Bring realm ctx's document's layout up to date (style changes start
 * transitions there: anim_api.c). */
void layout_api_update(JSContextHandle ctx);
void layout_api_update_sizes(JSContextHandle ctx);   /* (for sizes only: resize observers) */

#ifdef __cplusplus
}
#endif

#endif
