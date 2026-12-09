#ifndef GPU_CLIENT_H
#define GPU_CLIENT_H

/* A tab's side of the GPU process (SANDBOX_DESIGN.md section 5.2): what it
 * draws goes there as display lists (gpu_wire.h), with the glyph atlas bands
 * and decoded images they name, each sent once (and again when it changes). */

#include <stdbool.h>
#include <stdint.h>
#include <windows.h>
#include "display_list.h"
#include "gpu_wire.h"
#include "proto.h"

/* Attach to the draw channel the coordinator gave the tab (side 0). */
bool gpu_client_attach(HANDLE section, HANDLE ev0, HANDLE ev1);
/* A playing video's frame from the video thread (media_source_api.c g_video_sink). */
struct ImageCache;
bool gpu_client_video_frame(struct ImageCache *cache, const char *key, int w, int h, const uint8_t *px);
/* A canvas's presented frame, the size of the last, straight to the GPU process and redrawn where the last
 * list draws it; false: not so (the page's next frame sends it). */
bool gpu_client_canvas_frame(struct ImageCache *cache, int handle, int w, int h, const uint8_t *px);
/* (the same as YUV planes, media_buffer.h's MediaYuv: the GPU process makes them RGB, TG_IMAGE_YUV) */
struct MediaYuv;
bool gpu_client_video_frame_yuv(struct ImageCache *cache, const char *key, const struct MediaYuv *y);

/* A new GPU process: forget what the old one had, so everything goes again. */
void gpu_client_reset(void);

/* Send the resources dl needs and dl itself (a layer's display list) with
 * header hdr (its counts filled in here).  False if the channel is broken. */
bool gpu_client_send(const DisplayList *dl, const GpuFrame *hdr);
/* Just before a frame: its layer of what stays put as the viewport scrolls
 * (TG_LAYER), the same way. */
bool gpu_client_send_layer(const DisplayList *dl, const GpuFrame *hdr);
/* Just before a frame: the part of its layer that changed (TG_DAMAGE). */
bool gpu_client_send_damage(const TgDamage *d);
bool gpu_client_send_keep(const TgKeep *k);
/* The slots' table the tab's compositor thread writes (proto.h TG_SLOTS), NULL none;
 * TG_SLOTS before a frame that has them. */
TgProps *gpu_client_props(void);
AudioRing *gpu_client_audio_ring(void);
bool gpu_client_send_slots(const TgSlotsOn *s);
/* Just before a frame: an animation the compositor runs (TG_ANIM, then its
 * layer's list, TG_ANIM_LIST). */
bool gpu_client_send_anim(const TgAnim *a, const float (*samples)[7], const DisplayList *dl, const GpuFrame *hdr);

/* Take what the GPU process sent: 1 a frame was drawn (*frame), 0 nothing
 * (yet), -1 the channel broke. */
int gpu_client_poll(uint32_t *frame);

/* Image handle's pixels from the GPU process (straight RGBA, malloc'ed into
 * *rgba, the caller frees): sent there first if it hasn't it, then read back
 * (TG_READ); waits up to timeout_ms.  What the page reads of an image the
 * GPU draws (an SVG, a filter's, a gradient). */
bool gpu_client_read_image(int handle, int *w, int *h, uint8_t **rgba, int timeout_ms);
/* What 2D canvases drew (a TG_CANVAS message, n bytes), to the GPU process. */
bool gpu_client_send_canvas(const uint8_t *msg, size_t n);

/* The channel's event, to wait on. */
HANDLE gpu_client_event(void);
bool gpu_client_arm(void);
void gpu_client_disarm(void);

/* Encode dl as a TG_FRAME message (gpu_wire.h) into *out (malloc'd, the
 * caller frees): its length, 0 if out of memory.  Image handles at or
 * beyond max_image are left as they are (the decoder drops them). */
uint32_t gpu_encode_frame(const DisplayList *dl, const GpuFrame *hdr, uint8_t **out);

#endif
