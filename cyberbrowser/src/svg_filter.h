#ifndef SVG_FILTER_H
#define SVG_FILTER_H

/* The filter property with url() in it, on the CPU: a function list applied to a layer
 * of what the box and its subtree painted (Filter Effects 1). */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "html_dom.h"
#include "ipc/proto.h"

typedef struct SvgFilterEnv {
    HtmlDocument *doc;
    /* a primitive's attribute or presentation property, NULL if not set */
    const char *(*prop)(void *ud, HtmlNode *n, const char *name, char *buf, size_t bufn);
    /* a CSS color to rgba, 0..1 */
    bool (*color)(void *ud, const char *text, double *rgba);
    /* an feImage's image, decoded (false: not there, or not yet) */
    bool (*image)(void *ud, const char *href, const uint8_t **px, int *w, int *h, int *ch);
    /* the element `id` rendered in user space over w x h, straight RGBA (malloc'ed) */
    bool (*element)(void *ud, const char *id, int w, int h, const uint8_t **px, int *ch);
    void *ud;
    double current[4];   /* currentColor */
    bool user_zero;      /* user space from the surface's corner (SVG elements), not the box's */
    /* another document's, by its URL (the part before '#'): NULL not there (yet) */
    HtmlDocument *(*ext_doc)(void *ud, const char *url, const char *mods);   /* (mods: the url()'s modifiers after it, "" none) */
    float origin[2];     /* (user_zero: user space's origin in the surface, a margin round the viewport) */
    /* (svg_filter_compile: an feImage's image as an image cache handle and its size, -1 not there (yet);
     * the element `id` drawn in user space over w x h, its handle) */
    int (*image_handle)(void *ud, const char *href, int *w, int *h);
    int (*element_handle)(void *ud, const char *id, int w, int h);
} SvgFilterEnv;

/* A filter list as ops the GPU process runs (TG_IMAGE_FX): over the source
 * image (TG_FX_IN_SOURCE), W x H; the last op's result is the filtered image. */
typedef struct SvgFxProg {
    TgFxOp ops[TG_FX_MAX_OPS];
    int nops;
    float *tab;
    int ntab, tabcap;
    bool overflow;   /* (too many ops or too big a table: not run) */
    bool pending;    /* (an feImage's image still to come) */
} SvgFxProg;

/* (true while a filter of another document runs: its nodes are not the page's) */
extern _Thread_local bool svg_filter_in_ext;

/* The filter element's region, x0 y0 x1 y1, for a reference box x y w h. */
void svg_filter_region(const SvgFilterEnv *env, HtmlNode *flt, const float box[4], float out[4]);

/* `layer` (W x H x 4, straight RGBA, the viewport's) through the list, in place. */
bool svg_filter_apply(const SvgFilterEnv *env, const char *list, const float box[4], float fs,
                      uint8_t *layer, int W, int H);

/* The list as ops (P's table malloc'ed: svg_filter_prog_free); false: it can't be run on the GPU. */
bool svg_filter_compile(const SvgFilterEnv *env, const char *list, const float box[4], float fs, int W, int H, SvgFxProg *P);
void svg_filter_prog_free(SvgFxProg *P);

#endif
