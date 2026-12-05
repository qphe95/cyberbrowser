#ifndef IMAGE_CACHE_H
#define IMAGE_CACHE_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ImageCache ImageCache;

/* Callback invoked on the main thread when an async image load completes.
 * The URL is provided for identification; user_data is the pointer passed to
 * image_cache_load_async(). */
typedef void (*ImageLoadCallback)(const char *url, void *user_data);

ImageCache *image_cache_create(void);
/* Whether an image source that is a local path is read from disk (default
 * true; a tab process reads no files). */
void image_cache_allow_local_files(bool allow);
void        image_cache_destroy(ImageCache *cache);

/* Load an image from a local path or an http(s) URL. Returns a handle >= 0 or -1 on failure. */
int image_cache_load(ImageCache *cache, const char *url_or_path);

/* Start loading an image asynchronously. Returns a handle >= 0 immediately, or
 * -1 on failure. The handle may refer to a placeholder entry until the load
 * completes; use image_cache_get() to test whether decoded pixels are available.
 * When the download and decode finish, callback(url, user_data) is invoked from
 * image_cache_process_pending(). */
int image_cache_load_async(ImageCache *cache, const char *url_or_path,
                           ImageLoadCallback callback, void *user_data);

/* Poll pending async loads. Decode completed downloads and invoke callbacks.
 * Returns true if any pending operation made progress. */
bool image_cache_process_pending(ImageCache *cache);

/* Block until all pending async loads have completed or errored, then process
 * them.  Useful for tests and final cleanup before shutdown. */
void image_cache_wait_pending(ImageCache *cache);
/* The same, giving up after timeout_ms; true when nothing is pending. */
bool image_cache_wait_pending_ms(ImageCache *cache, int timeout_ms);

/* Returns true while at least one async load has not yet completed or errored. */
bool image_cache_has_pending(ImageCache *cache);
/* (only what holds the document's load event: not the engine's paint images, nor re-decodes) */
bool image_cache_has_pending_load(ImageCache *cache);
void image_cache_log_pending_load(ImageCache *cache);
/* True while an entry is queued or being fetched or decoded (finished ones
 * whose notification is not delivered yet do not count). */
bool image_cache_has_work(ImageCache *cache);
/* Entries queued or being worked on, and finished ones whose notification
 * image_cache_process_pending has not delivered yet (debugging). */
void image_cache_pending_counts(ImageCache *cache, int *working, int *undelivered);

/* Request an image for painting at want_w x want_h pixels (0 = natural
 * size).  Starts the fetch when needed and returns the handle at once; the
 * decode targets the largest size requested (JPEG/WebP decode scaled down,
 * SVG rasterizes at that size).  Thread-safe. */
int image_cache_request(ImageCache *cache, const char *url_or_path, int want_w, int want_h);
void image_cache_retry_failed(ImageCache *cache, const char *url_or_path);

/* Natural (intrinsic) size of an image, available as soon as its header has
 * been fetched — before any pixels are decoded.  Starts the fetch when
 * needed.  Returns false while unknown.  Thread-safe (layout threads). */
/* Moves when a natural size a layout asked for and didn't get arrives (on the
 * loading thread): layouts from before it are out of date. */
uint64_t image_cache_size_generation(void);
bool image_cache_natural_size_paint(ImageCache *c, const char *url_or_path, int *out_w, int *out_h);
bool image_cache_natural_size(ImageCache *cache, const char *url_or_path,
                              int *out_w, int *out_h);
bool image_cache_get_natural(ImageCache *cache, int handle, int *out_w, int *out_h);
/* Whether the image is a vector one (SVG). */
bool image_cache_is_vector(ImageCache *cache, int handle);

/* What of its size an image has of its own (an SVG may have none): *dims
 * bit 1 a width, 2 a height, 4 a ratio (*ratio, width / height).  False
 * while unknown. */
bool image_cache_intrinsic(ImageCache *cache, const char *url_or_path, unsigned *dims, float *ratio);

/* Load status (starts the fetch when needed): 1 = fetched and sized (decode
 * may still be running), 0 = in flight, -1 = failed.  Thread-safe. */
int image_cache_status(ImageCache *cache, const char *url_or_path);
bool image_cache_known(ImageCache *cache, const char *url_or_path);

/* Called (on the image_cache_process_pending thread) whenever any image
 * becomes sized, decoded or fails, in addition to per-load callbacks. */
void image_cache_set_notify(ImageCache *cache, ImageLoadCallback callback, void *user_data);

/* Wait up to timeout_ms for any image to make progress.  Returns true when a
 * notification is ready for image_cache_process_pending(). */
bool image_cache_wait_progress(ImageCache *cache, int timeout_ms);

typedef struct ImageCacheStats {
    int entries, ready, pending, errors;
    size_t pixel_bytes, compressed_bytes;
} ImageCacheStats;
void image_cache_stats(ImageCache *cache, ImageCacheStats *out);

/* Insert or replace pixels the caller decoded itself (video frames) under
 * `key`; returns its handle, or -1. */
/* Whether handle's pixels are all opaque (a video's frame). */
bool image_cache_opaque(ImageCache *c, int handle);
int image_cache_put_rgba(ImageCache *cache, const char *key, int w, int h, const uint8_t *rgba);

/* An image the GPU draws: key's entry (new or replaced, as put_rgba) is
 * display list dl (copied) drawn over transparency at w x h, its top left
 * at 0, 0; it has no pixels here (image_cache_get: false), the GPU process
 * draws it (TG_IMAGE_DL).  Its handle, or -1. */
struct DisplayList;
int image_cache_put_dl(ImageCache *cache, const char *key, int w, int h, const struct DisplayList *dl);
/* handle's display list and size, if it is one the GPU draws. */
bool image_cache_get_dl(ImageCache *cache, int handle, int *w, int *h, const struct DisplayList **dl);
/* Insert or replace an image the GPU process makes through a filter
 * (TG_IMAGE_FX): fx is a TgFx and its ops and table, copied. */
int image_cache_put_fx(ImageCache *cache, const char *key, int w, int h, const void *fx, size_t len);
/* (and one the GPU draws from vector paths, TG_IMAGE_VEC's bytes after its TgImage: svg_render_vec's) */
int image_cache_put_vec(ImageCache *cache, const char *key, int w, int h, const void *vec, size_t len);
/* A 2D canvas's bitmap under key (browser/canvas2d.c): drawn and kept in the
 * GPU process (TG_CANVAS, the handle its target), never here; w x h. */
int image_cache_put_canvas(ImageCache *c, const char *key, int w, int h);
/* (a video's frame the video thread sent the GPU process itself: its size and a new generation here, the
 * pixels only there; image_cache_gpu_only says so, by key) */
int image_cache_put_gpu(ImageCache *c, const char *key, int w, int h);
bool image_cache_gpu_only(ImageCache *c, const char *key);
/* An image's pixels as the GPU process has them now, read back (straight
 * RGBA, malloc'ed): on the reader's thread only, false elsewhere. */
bool image_cache_read_now(int handle, int *w, int *h, uint8_t **rgba);
/* handle's filter (or vector drawing) and size, if it is one the GPU makes so;
 * *type TG_IMAGE_FX or TG_IMAGE_VEC (the message its bytes go in). */
bool image_cache_get_fx(ImageCache *cache, int handle, int *w, int *h, const uint8_t **fx, size_t *len, int *type);
/* Where pixels come from for an image the GPU draws (an SVG, a filter's, a
 * gradient), when something here reads them (a canvas, shape-outside): the
 * GPU process's readback (the tab), or the harness's own GPU.  Called only
 * on the thread that set it. */
typedef bool (*ImageReader)(int handle, int *w, int *h, uint8_t **rgba);
void image_cache_set_reader(ImageReader reader);
/* Whether handle's image is there to draw (pixels, or one the GPU makes), and its size. */
bool image_cache_ready(ImageCache *cache, int handle, int *w, int *h);
/* (a blob: URL's bytes, copied, for images fetched from it) */
void image_cache_blob_register(const char *url, const uint8_t *bytes, size_t n);

/* Get decoded RGBA pixels (top-left origin).  Width and height are those of
 * the decoded pixels (possibly smaller than the natural size).  Returns
 * false if the handle is invalid or not decoded yet.  The pointer stays
 * valid until the next image_cache_process_pending() call. */
bool image_cache_get(ImageCache *cache, int handle,
                     int *out_width, int *out_height, int *out_channels,
                     uint8_t **out_pixels);

/* Which pixels image_cache_get would return: a number new for each decode
 * or replacement (a video frame), 0 while there are none.  A copy of the
 * pixels taken at generation g is current while this stays g. */
uint64_t image_cache_generation(ImageCache *cache, int handle);
/* (moves when an image gets its first pixels, or pixels of another size: what a display list
 * painted of the images can change; new pixels of the same size, a video's or a canvas's next
 * frame, are drawn by the same handle) */
uint64_t image_cache_shape_generation(void);

/* The fetched bytes of url_or_path (an SVG document's text, say), once in; false before
 * then or never asked for.  They stay while the cache does. */
bool image_cache_bytes(ImageCache *cache, const char *url_or_path, const uint8_t **out, size_t *n);
/* (its response's Access-Control-Allow-Origin into acao, "" none, and whether credentials were allowed; false: not loaded) */
bool image_cache_cors(ImageCache *cache, const char *url_or_path, char *acao, size_t cap, bool *acac);

/* An animated GIF's frames: their count (1 a still image, 0 not in yet) and delays in ms; frame k > 0
 * put in the cache as "cbgif<k>:" + url_or_path. */
int image_cache_anim_frames(ImageCache *cache, const char *url_or_path, int *delays, int cap);

#ifdef __cplusplus
}
#endif

#endif /* IMAGE_CACHE_H */
