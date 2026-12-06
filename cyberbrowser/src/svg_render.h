#ifndef SVG_RENDER_H
#define SVG_RENDER_H

/* SVG drawing for <img src=.svg> and inline <svg> elements: PlutoSVG
 * (src/third_party/plutosvg) recording what it paints, which the GPU process
 * draws (svg_render_vec); nothing is drawn here. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Intrinsic size of an SVG document (its width/height, else the viewBox);
 * false when it cannot be parsed. */
bool svg_intrinsic_size(const char *data, size_t len, float *w, float *h);


/* (recording: an element's filter and CSS mask, over an image of what it drew
 * (handle src, w x h), as images the GPU makes: their handles, -1 as it was;
 * set by whoever records, svg_render_vec its own for an image's filters) */
struct SvgFxProg;
typedef int (*svg_vec_filter_fn)(const char *filter, const float box[4], int margin, int w, int h, int src);
typedef int (*svg_vec_mask_fn)(const char *mask, const float fill[4], const float stroke[4], const float view[4],
                               const float space[4], int w, int h, int src);
extern __thread svg_vec_filter_fn svg_vec_filter_hook;
extern __thread svg_vec_mask_fn svg_vec_mask_hook;
/* (a filter program over image src as an image of the cache's: its handle) */
int svg_render_put_fx(const struct SvgFxProg *P, int src, int w, int h);

/* The same drawing recorded for the GPU process to draw (TG_IMAGE_VEC):
 * *out (malloc'ed, *out_len bytes) is a TgVec, its layers' sizes, its ops and
 * its table, layer 0 the image, w x h (*out_w, *out_h).  Images it draws
 * from go to put_image (straight RGBA, w x h): their handles.  False when
 * it can't be recorded (too big, nothing to draw). */
/* The SVG has filters of its own: svg_render_vec parses it into the DOM for them, which only the
 * DOM's thread may do (elsewhere it's drawn without them). */
bool svg_render_needs_dom(const char *data, size_t len);
bool svg_render_vec(const char *data, size_t len, int w, int h, uint32_t current_color,
                    int (*put_image)(void *ud, const uint8_t *rgba, int w, int h), void *ud,
                    uint8_t **out, size_t *out_len, int *out_w, int *out_h);

/* (each slot's (an animated child's, 1 .. SVG_SLOT_LIN_MAX at k - 1) parent matrix, its linear part a b c d,
 * as the last recording of it had it: what takes the element's move into the image's pixels; the tab's
 * compositor thread reads it to write that move to the table) */
#define SVG_SLOT_LIN_MAX 64
extern float g_svg_slot_lin[SVG_SLOT_LIN_MAX][4];

#endif
