#ifndef MEDIA_BUFFER_H
#define MEDIA_BUFFER_H

/* One SourceBuffer's media.  MSE appends an initialization segment and then
 * media segments (fragmented MP4 or WebM); they are demuxed with ffmpeg into
 * timed samples, which give the buffered ranges and, for video, the frame
 * shown at a given time (decoded on demand).
 *
 * Built without ffmpeg (CYBER_HAVE_FFMPEG undefined) nothing is ever parsed:
 * appends succeed and nothing is buffered. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct MediaBuffer MediaBuffer;

typedef enum { MEDIA_KIND_UNKNOWN = 0, MEDIA_KIND_VIDEO, MEDIA_KIND_AUDIO } MediaKind;

typedef struct { double start, end; } MediaRange;

/* True when this build can demux and decode (it was linked with ffmpeg). */
bool media_available(void);

/* Whether a MIME type with codecs ("video/mp4; codecs=\"avc1.64001f\"") can
 * be played: the container and every codec named must be supported. */
bool media_type_supported(const char *mime_type);

MediaBuffer *media_buffer_create(const char *mime_type);
void media_buffer_destroy(MediaBuffer *mb);

/* Append bytes: an initialization segment, media segments, or part of one
 * (the incomplete tail waits for the next append).  timestamp_offset (s) is
 * added to the media timestamps.  False on bytes that cannot be parsed. */
bool media_buffer_append(MediaBuffer *mb, const uint8_t *data, size_t len, double timestamp_offset);

/* A whole file (a plain video.src, ordinary MP4 or WebM rather than segments):
 * its samples and parameters.  False on bytes that cannot be parsed. */
bool media_buffer_load_wav(MediaBuffer *mb, const uint8_t *d, size_t n);
bool media_buffer_load_whole(MediaBuffer *mb, const uint8_t *data, size_t len);

/* SourceBuffer.remove(): drop the samples presented in [start, end). */
void media_buffer_remove(MediaBuffer *mb, double start, double end);

/* SourceBuffer.abort(): forget a partially appended segment. */
void media_buffer_reset_parser(MediaBuffer *mb);

/* Buffered ranges in presentation order, merged; returns the count. */
int media_buffer_ranges(MediaBuffer *mb, MediaRange *out, int max);

bool media_buffer_has_init(const MediaBuffer *mb);
MediaKind media_buffer_kind(const MediaBuffer *mb);
/* Duration the initialization segment declares (s), 0 when unknown. */
double media_buffer_duration(const MediaBuffer *mb);
void media_buffer_video_size(const MediaBuffer *mb, int *w, int *h);

/* RGBA pixels (w*h*4, top-left origin) of the video frame shown at time t.
 * The pointer stays valid until the next call on this buffer.  *frame_id
 * changes whenever a different frame is returned. */
bool media_buffer_frame_at(MediaBuffer *mb, double t, const uint8_t **rgba, int *w, int *h,
                           uint64_t *frame_id);

/* As media_buffer_frame_at, but only if that frame is decoded already (false,
 * and it is asked for, when not); the frame returned before stays valid then. */
bool media_buffer_frame_ready(MediaBuffer *mb, double t, const uint8_t **rgba, int *w, int *h,
                              uint64_t *frame_id);
/* A decoded frame's planes as they came, 8-bit 4:2:0 (Y w x h, U and V (w+1)/2 x (h+1)/2), and the matrix taking
 * its samples (0..1, as an 8-bit texture reads them) to RGB: r = m[0..3] . (y, u, v, 1), g = m[4..7], b = m[8..11],
 * its own colorspace and range, as media_buffer_frame_at's conversion makes them. */
typedef struct MediaYuv {
    const uint8_t *plane[3];
    int stride[3];
    int w, h;
    float m[12];
    uint64_t id;
    /* (a reference keeping the planes: the consumer's, given back by release(ref) once it is done with them,
     * the GPU process's copy made; NULL none) */
    void *ref;
    void (*release)(void *ref);
} MediaYuv;
/* (where decoders put 8-bit 4:2:0 frames a YUV consumer takes: memory the GPU process reads them from, no copy;
 * NULL, or alloc returning NULL: ffmpeg's own. The tab's, gpu_client.c; any thread) */
extern void *(*g_media_frame_alloc)(size_t bytes);
extern void (*g_media_frame_free)(void *p, size_t bytes);
/* As media_buffer_frame_ready, the frame as YUV planes, for a consumer that converts them itself (the video
 * thread's, to the GPU process): from then on the buffer's frames aren't made RGBA unless asked for.  False when
 * not decoded yet (out->w 0), or decoded but not 8-bit 4:2:0 (out->w -1: media_buffer_frame_ready has it).  Valid
 * as media_buffer_frame_ready's. */
bool media_buffer_frame_ready_yuv(MediaBuffer *mb, double t, MediaYuv *out);

/* Called with a buffer about to be destroyed (another thread's use of it ends first). */
extern void (*g_media_buffer_destroy_hook)(MediaBuffer *mb);

/* Start decoding the frame at time t without waiting for it, so that a
 * later media_buffer_frame_at(t) finds it decoded. */
void media_buffer_prefetch(MediaBuffer *mb, double t);

/* WebCodecs' decoders: codec a WebCodecs codec string ("avc1.*", "vp09.*", "mp4a.40.2", "opus"), extra its
 * description.  A decode's outputs: video I420 (Y w*h, then U and V of (w+1)/2 x (h+1)/2), audio f32-planar. */
typedef struct MediaCodec MediaCodec;
typedef struct {
    int video;
    int64_t pts, duration;
    int width, height;
    int rate, channels, frames;
    uint8_t *data;
    size_t size;
} MediaCodecFrame;
bool media_codec_supported(int video, const char *codec);
MediaCodec *media_codec_open(int video, const char *codec, const uint8_t *extra, size_t extra_n, int rate, int channels);
/* (d NULL: flush, the frames it held; the count of outputs, -1 a decoding error) */
int media_codec_decode(MediaCodec *c, const uint8_t *d, size_t n, int64_t pts, int64_t dur, MediaCodecFrame *out, int max);
void media_codec_frame_free(MediaCodecFrame *f);
void media_codec_close(MediaCodec *c);

/* An audio buffer read as interleaved stereo float at rate (Hz), from media time t on (a player's output): frames
 * written to out (silence where there is no sound), the count of them with sound. Reads continuing where the last
 * ended decode on; any other t starts again there. Any one thread; the buffer outlives it. */
typedef struct MediaAudio MediaAudio;
MediaAudio *media_audio_open(MediaBuffer *mb);
int media_audio_read(MediaAudio *a, double t, float *out, int frames, int rate);
void media_audio_close(MediaAudio *a);

#endif
