#ifndef PAGE_GPU_H
#define PAGE_GPU_H

/* The harness's screenshots drawn by the GPU (page_gpu.c): the Vulkan
 * backend in this process, with the page engine's resources. */

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "display_list.h"

/* dl drawn w x h into rgb (w * h * 3, R G B); false without Vulkan. */
bool page_gpu_render(const DisplayList *dl, int w, int h, uint8_t *rgb);
/* Image handle's pixels drawn by the GPU here (straight RGBA, malloc'ed):
 * the harness's image_cache_set_reader. */
bool page_gpu_read_image(int handle, int *w, int *h, uint8_t **rgba);
/* What 2D canvases drew (a TG_CANVAS message), drawn here: canvas2d_set_flusher's. */
bool page_gpu_canvas(const uint8_t *msg, size_t n);
/* The same as a JPEG at path. */
bool page_gpu_jpg(const DisplayList *dl, const char *path, int w, int h);

#endif
