/* MSE media buffers: segment framing, demux to samples, buffered ranges and
 * video decode on a worker thread (media_buffer.h). */
#include "media_buffer.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ---- MIME types (no ffmpeg needed) ---- */

/* (media_buffer.h: told of a buffer about to go) */
void (*g_media_buffer_destroy_hook)(MediaBuffer *mb);

static bool str_has_ci(const char *s, const char *needle)
{
    size_t n = strlen(needle);
    for (; *s; s++)
        if (strncasecmp(s, needle, n) == 0) return true;
    return false;
}

/* Codecs the decoder set (tools/build_ffmpeg.sh) handles. */
static bool codec_supported(const char *c, bool webm)
{
    while (*c == ' ' || *c == '"' || *c == '\'') c++;
    if (strncasecmp(c, "avc1", 4) == 0 || strncasecmp(c, "avc3", 4) == 0) return !webm;
    if (strncasecmp(c, "mp4a", 4) == 0) return !webm;
    if (strncasecmp(c, "vp9", 3) == 0 || strncasecmp(c, "vp09", 4) == 0) return true;
    if (strncasecmp(c, "opus", 4) == 0) return true;
    return false;
}

bool media_type_supported(const char *mime)
{
    if (!mime || !media_available()) return false;
    while (isspace((unsigned char)*mime)) mime++;
    bool webm = strncasecmp(mime, "video/webm", 10) == 0 || strncasecmp(mime, "audio/webm", 10) == 0;
    bool mp4 = strncasecmp(mime, "video/mp4", 9) == 0 || strncasecmp(mime, "audio/mp4", 9) == 0;
    /* (WAVE: its header read, media_buffer_load_wav; PCM is all a type says) */
    if (!strncasecmp(mime, "audio/wav", 9) || !strncasecmp(mime, "audio/x-wav", 11) || !strncasecmp(mime, "audio/wave", 10) ||
        !strncasecmp(mime, "audio/vnd.wave", 14)) return true;
    if (!webm && !mp4) return false;
    const char *chs = strstr(mime, "channels=");
    if (chs) {
        long n = strtol(chs + 9, NULL, 10);
        if (n < 1 || n > 32) return false;
    }
    const char *codecs = strstr(mime, "codecs=");
    if (!codecs) return true;
    codecs += 7;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", codecs);
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ","))
        if (!codec_supported(tok, webm)) return false;
    return true;
}

#ifndef CYBER_HAVE_FFMPEG

struct MediaBuffer { int unused; };

bool media_available(void) { return false; }
MediaBuffer *media_buffer_create(const char *m) { (void)m; return calloc(1, sizeof(MediaBuffer)); }
void media_buffer_destroy(MediaBuffer *mb) { free(mb); }
bool media_buffer_append(MediaBuffer *mb, const uint8_t *d, size_t n, double o)
{ (void)mb; (void)d; (void)n; (void)o; return true; }
bool media_buffer_load_whole(MediaBuffer *mb, const uint8_t *d, size_t n) { (void)mb; (void)d; (void)n; return false; }
bool media_buffer_load_wav(MediaBuffer *mb, const uint8_t *d, size_t n) { (void)mb; (void)d; (void)n; return false; }
void media_buffer_remove(MediaBuffer *mb, double s, double e) { (void)mb; (void)s; (void)e; }
void media_buffer_reset_parser(MediaBuffer *mb) { (void)mb; }
int media_buffer_ranges(MediaBuffer *mb, MediaRange *o, int m) { (void)mb; (void)o; (void)m; return 0; }
bool media_buffer_has_init(const MediaBuffer *mb) { (void)mb; return false; }
MediaKind media_buffer_kind(const MediaBuffer *mb) { (void)mb; return MEDIA_KIND_UNKNOWN; }
double media_buffer_duration(const MediaBuffer *mb) { (void)mb; return 0.0; }
void media_buffer_video_size(const MediaBuffer *mb, int *w, int *h) { (void)mb; *w = *h = 0; }
bool media_buffer_frame_at(MediaBuffer *mb, double t, const uint8_t **p, int *w, int *h, uint64_t *id)
{ (void)mb; (void)t; (void)p; (void)w; (void)h; (void)id; return false; }
bool media_buffer_frame_ready(MediaBuffer *mb, double t, const uint8_t **p, int *w, int *h, uint64_t *id)
{ (void)mb; (void)t; (void)p; (void)w; (void)h; (void)id; return false; }
bool media_buffer_frame_ready_yuv(MediaBuffer *mb, double t, MediaYuv *out) { (void)mb; (void)t; (void)out; return false; }
&
bool media_codec_supported(int video, const char *codec) { (void)video; (void)codec; return false; }
MediaCodec *media_codec_open(int video, const char *codec, const uint8_t *extra, size_t extra_n, int rate, int channels)
{ (void)video; (void)codec; (void)extra; (void)extra_n; (void)rate; (void)channels; return NULL; }
int media_codec_decode(MediaCodec *c, const uint8_t *d, size_t n, int64_t pts, int64_t dur, MediaCodecFrame *out, int max)
{ (void)c; (void)d; (void)n; (void)pts; (void)dur; (void)out; (void)max; return -1; }
void media_codec_frame_free(MediaCodecFrame *f) { (void)f; }
void media_codec_close(MediaCodec *c) { (void)c; }
MediaAudio *media_audio_open(MediaBuffer *mb) { (void)mb; return NULL; }
int media_audio_read(MediaAudio *a, double t, float *out, int frames, int rate) { (void)a; (void)t; (void)rate; memset(out, 0, (size_t)frames * 2 * sizeof(float)); return 0; }
void media_audio_close(MediaAudio *a) { (void)a; }

#else

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#include <pthread.h>

bool media_available(void) { return true; }

typedef struct Sample {
    double pts, dts, dur;       /* seconds, timestampOffset applied */
    bool key;
    uint8_t *data;
    int size;
} Sample;

struct MediaBuffer {
    bool webm;
    MediaKind kind;

    uint8_t *init;              /* initialization segment */
    size_t init_len;
    uint8_t *pending;           /* incomplete trailing box / element */
    size_t pending_len;
    /* (WebM: a cluster still arriving, whose complete blocks were demuxed: what of its body is left, and its
     * Timecode element, for the blocks still to come; webm_cluster_part) */
    bool in_cluster;
    uint64_t cluster_left;
    uint8_t cluster_tc[16];
    int cluster_tc_len;

    Sample *s;                  /* decode order */
    int n, cap;

    AVCodecParameters *par;
    double duration;
    int width, height;

    MediaRange *ranges;         /* cache, rebuilt when dirty */
    int nranges;
    bool ranges_dirty;

    /* Video decode, on the buffer's worker thread (started at the first
     * frame asked for).  It decodes the frame painting asks for and the
     * next few after it into slots, so that the next paint finds its frame
     * there; painting waits only for a frame not decoded yet.  mu guards
     * the samples (appends and removals happen on the JS thread, the
     * worker feeds the decoder from them), the slots and the request; the
     * decoder state is the worker's alone. */
    pthread_mutex_t mu;
    pthread_cond_t wake;        /* worker: a request, a reset, stop */
    pthread_cond_t ready;       /* painting: a frame published, or the worker gave up */
    pthread_t worker;
    bool worker_on, stop;
    bool reset;                 /* the samples changed: decode from a keyframe again */
    int64_t want;               /* us: the frame asked for (INT64_MIN = none) */
    bool want_failed;           /* the worker could not produce it */
    uint64_t gen;               /* bumped by each request */
    AVCodecContext *dec;
    int next_feed;              /* index of the next sample to send, -1 = reset */
    int64_t last_out_pts;       /* us, of the newest frame received */
    AVFrame *frame;
    struct SwsContext *sws;
    struct VFrame {
        uint8_t *rgba;
        int w, h;
        int64_t pts;            /* us, INT64_MIN = empty */
        uint64_t id;
        AVFrame *yuv;           /* (the decoder's frame, a reference: 8-bit 4:2:0 ones; else empty) */
        bool rgba_ok;           /* (rgba is this frame's: made by the worker, or when first asked for) */
    } slot[4];
    bool yuv_out;               /* (a consumer takes the frames as YUV: the worker makes no RGBA of them) */
    uint64_t rgba_seen;         /* (frame_id when an RGBA consumer last took one: the worker makes them again a while,
                                 * so a canvas drawing a playing video doesn't convert each frame on its thread) */
    struct SwsContext *sws_late;   /* (RGBA made when asked for, under mu, not the worker's) */
    int shown;                  /* the slot painting holds (until its next call), -1 */
    uint64_t frame_id;
};
#define VSLOTS 4
#define VAHEAD 3    /* frames decoded past the one asked for */

#define US 1000000.0

/* ---- byte framing ---- */

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }

/* One MP4 box at p[0..n): its size (0 = incomplete header), its type. */
static uint64_t mp4_box(const uint8_t *p, size_t n, uint32_t *type)
{
    if (n < 8) return 0;
    uint64_t size = be32(p);
    *type = be32(p + 4);
    if (size == 1) {
        if (n < 16) return 0;
        size = be64(p + 8);
    } else if (size == 0) {
        size = n;               /* to the end of the data */
    }
    return size < 8 ? 8 : size;
}

#define FOURCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

/* EBML variable-length integer: returns its length (0 = incomplete/bad).
 * keep_marker leaves the length marker in (element IDs). */
static int ebml_vint(const uint8_t *p, size_t n, uint64_t *v, bool keep_marker, bool *unknown)
{
    if (n < 1 || p[0] == 0) return 0;
    int len = 1;
    while (!(p[0] & (0x80 >> (len - 1)))) len++;
    if ((size_t)len > n) return 0;
    uint64_t x = keep_marker ? p[0] : (p[0] & (0xFF >> len));
    bool all_ones = (p[0] & (0xFF >> len)) == (0xFF >> len);
    for (int i = 1; i < len; i++) {
        x = x << 8 | p[i];
        if (p[i] != 0xFF) all_ones = false;
    }
    if (unknown) *unknown = !keep_marker && all_ones;
    *v = x;
    return len;
}

/* One EBML element header: total header length (0 = incomplete). */
static int ebml_elem(const uint8_t *p, size_t n, uint64_t *id, uint64_t *size, bool *unknown)
{
    int a = ebml_vint(p, n, id, true, NULL);
    if (!a) return 0;
    int b = ebml_vint(p + a, n - (size_t)a, size, false, unknown);
    if (!b) return 0;
    return a + b;
}

#define EBML_HEADER 0x1A45DFA3u
#define EBML_SEGMENT 0x18538067u
#define EBML_CLUSTER 0x1F43B675u
#define EBML_TRACKS 0x1654AE6Bu

/* Split buf[0..n) into an initialization segment (*init_end > 0 when one
 * is complete) and the complete media data [*media_beg, *media_end).
 * Bytes from *media_end on are kept for the next append. */
static void frame_mp4(const uint8_t *buf, size_t n, size_t *init_end,
                      size_t *media_beg, size_t *media_end)
{
    *init_end = 0;
    *media_beg = *media_end = 0;
    size_t off = 0;
    bool in_media = false;
    while (off < n) {
        uint32_t type = 0;
        uint64_t size = mp4_box(buf + off, n - off, &type);
        if (!size || off + size > n) break;
        size_t end = off + (size_t)size;
        if (type == FOURCC('m', 'o', 'o', 'v')) {
            /* Everything up to here (ftyp, ...) is initialization. */
            *init_end = end;
            in_media = false;
            *media_beg = *media_end = 0;
        } else if (type != FOURCC('f', 't', 'y', 'p')) {
            if (!in_media) { *media_beg = off; in_media = true; }
            /* A fragment is usable once its mdat is complete. */
            if (type == FOURCC('m', 'd', 'a', 't')) *media_end = end;
        }
        off = end;
    }
    if (!*media_end) *media_beg = 0;
}

static void frame_webm(const uint8_t *buf, size_t n, size_t *init_end,
                       size_t *media_beg, size_t *media_end)
{
    *init_end = 0;
    *media_beg = *media_end = 0;
    size_t off = 0;
    uint64_t id, size;
    bool unknown;
    if (n >= 4 && be32(buf) == EBML_HEADER) {
        int h = ebml_elem(buf, n, &id, &size, &unknown);
        if (!h || off + h + size > n) return;
        off += h + (size_t)size;
        h = ebml_elem(buf + off, n - off, &id, &size, &unknown);
        if (!h || id != EBML_SEGMENT) return;
        off += h;                               /* into the Segment */
        bool tracks = false;
        while (off < n) {
            h = ebml_elem(buf + off, n - off, &id, &size, &unknown);
            if (!h) return;
            if (id == EBML_CLUSTER) break;
            if (unknown || off + h + size > n) return;
            if (id == EBML_TRACKS) tracks = true;
            off += h + (size_t)size;
        }
        if (!tracks) return;
        *init_end = off;
    }
    size_t beg = off;
    while (off < n) {
        int h = ebml_elem(buf + off, n - off, &id, &size, &unknown);
        if (!h) break;
        size_t end = unknown ? n : off + h + (size_t)size;
        if (end > n) break;
        if (id == EBML_CLUSTER) { *media_beg = beg; *media_end = end; }
        off = end;
    }
}

/* ---- demux ---- */

typedef struct {
    const uint8_t *a; size_t alen;      /* init segment */
    const uint8_t *b; size_t blen;      /* media data */
    int64_t pos;
} MemReader;

static int mem_read(void *opaque, uint8_t *out, int len)
{
    MemReader *r = opaque;
    int64_t total = (int64_t)(r->alen + r->blen);
    if (r->pos >= total) return AVERROR_EOF;
    int done = 0;
    while (done < len && r->pos < total) {
        const uint8_t *src;
        size_t avail;
        if (r->pos < (int64_t)r->alen) { src = r->a + r->pos; avail = r->alen - (size_t)r->pos; }
        else { src = r->b + (r->pos - (int64_t)r->alen); avail = (size_t)(total - r->pos); }
        size_t k = avail < (size_t)(len - done) ? avail : (size_t)(len - done);
        memcpy(out + done, src, k);
        done += (int)k;
        r->pos += (int64_t)k;
    }
    return done;
}

static int64_t mem_seek(void *opaque, int64_t off, int whence)
{
    MemReader *r = opaque;
    int64_t total = (int64_t)(r->alen + r->blen);
    if (whence & AVSEEK_SIZE) return total;
    whence &= ~AVSEEK_FORCE;
    int64_t p = whence == SEEK_SET ? off : whence == SEEK_CUR ? r->pos + off : total + off;
    if (p < 0 || p > total) return -1;
    r->pos = p;
    return p;
}

/* Open the concatenation init + media; NULL on failure. */
static AVFormatContext *open_demux(MediaBuffer *mb, MemReader *rd)
{
    const int iosz = 64 * 1024;
    uint8_t *iobuf = av_malloc(iosz);
    if (!iobuf) return NULL;
    AVIOContext *io = avio_alloc_context(iobuf, iosz, 0, rd, mem_read, NULL, mem_seek);
    if (!io) { av_free(iobuf); return NULL; }
    AVFormatContext *fmt = avformat_alloc_context();
    if (!fmt) { av_free(io->buffer); avio_context_free(&io); return NULL; }
    fmt->pb = io;
    fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    const AVInputFormat *ifmt = av_find_input_format(mb->webm ? "matroska" : "mov");
    if (avformat_open_input(&fmt, NULL, ifmt, NULL) < 0) {
        /* avformat_open_input frees fmt on failure, not the custom IO. */
        av_free(io->buffer);
        avio_context_free(&io);
        return NULL;
    }
    return fmt;
}

static void close_demux(AVFormatContext *fmt)
{
    if (!fmt) return;
    AVIOContext *io = fmt->pb;
    avformat_close_input(&fmt);
    if (io) { av_free(io->buffer); avio_context_free(&io); }
}

/* The stream this buffer carries: the first video stream, or else the first
 * audio stream (a file holds both). */
static int pick_stream(AVFormatContext *fmt)
{
    int audio = -1;
    for (unsigned i = 0; i < fmt->nb_streams; i++) {
        enum AVMediaType t = fmt->streams[i]->codecpar->codec_type;
        if (t == AVMEDIA_TYPE_VIDEO) return (int)i;
        if (t == AVMEDIA_TYPE_AUDIO && audio < 0) audio = (int)i;
    }
    return audio;
}

/* Codec parameters, kind, size and duration from an opened demuxer. */
static void take_stream_info(MediaBuffer *mb, AVFormatContext *fmt, int si)
{
    AVStream *st = fmt->streams[si];
    if (!mb->par) mb->par = avcodec_parameters_alloc();
    if (mb->par) avcodec_parameters_copy(mb->par, st->codecpar);
    mb->kind = st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO ? MEDIA_KIND_VIDEO : MEDIA_KIND_AUDIO;
    mb->width = st->codecpar->width;
    mb->height = st->codecpar->height;
    /* (CYBER_MEDIA_LOG: a video's own frame rate, as the container states it) */
    if (mb->kind == MEDIA_KIND_VIDEO && getenv("CYBER_MEDIA_LOG"))
        fprintf(stderr, "[media] video %dx%d %s: %.3f fps average, %.3f fps base\n", mb->width, mb->height,
                avcodec_get_name(st->codecpar->codec_id), av_q2d(st->avg_frame_rate), av_q2d(st->r_frame_rate));
    if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0)
        mb->duration = (double)fmt->duration / AV_TIME_BASE;
    else if (st->duration != AV_NOPTS_VALUE && st->duration > 0)
        mb->duration = (double)st->duration * av_q2d(st->time_base);
}

/* The initialization segment alone (matroska may want a cluster before it
 * opens; then the first media segment's demux provides the parameters). */
static void read_init(MediaBuffer *mb)
{
    MemReader rd = { mb->init, mb->init_len, NULL, 0, 0 };
    AVFormatContext *fmt = open_demux(mb, &rd);
    if (!fmt) return;
    int si = pick_stream(fmt);
    if (si >= 0) take_stream_info(mb, fmt, si);
    close_demux(fmt);
}

/* The samples changed (JS thread, mu held): the worker starts again from a
 * keyframe. */
static void decoder_reset(MediaBuffer *mb) { mb->reset = true; }

static int sample_dts_cmp(const void *a, const void *b)
{
    double x = ((const Sample *)a)->dts, y = ((const Sample *)b)->dts;
    return x < y ? -1 : x > y;
}

/* Replace what the new samples cover (coded frame removal) and add them. */
static void add_samples(MediaBuffer *mb, Sample *ns, int nn)
{
    if (nn <= 0) return;
    double lo = ns[0].pts, hi = ns[0].pts + ns[0].dur;
    for (int i = 1; i < nn; i++) {
        if (ns[i].pts < lo) lo = ns[i].pts;
        if (ns[i].pts + ns[i].dur > hi) hi = ns[i].pts + ns[i].dur;
    }
    int w = 0;
    for (int i = 0; i < mb->n; i++) {
        if (mb->s[i].pts >= lo - 1e-6 && mb->s[i].pts < hi - 1e-6) { free(mb->s[i].data); continue; }
        mb->s[w++] = mb->s[i];
    }
    bool removed = w != mb->n;
    mb->n = w;
    if (mb->n + nn > mb->cap) {
        int nc = mb->cap ? mb->cap : 256;
        while (nc < mb->n + nn) nc *= 2;
        Sample *s = realloc(mb->s, (size_t)nc * sizeof(Sample));
        if (!s) { for (int i = 0; i < nn; i++) free(ns[i].data); return; }
        mb->s = s;
        mb->cap = nc;
    }
    bool in_order = mb->n == 0 || mb->s[mb->n - 1].dts <= ns[0].dts;
    memcpy(mb->s + mb->n, ns, (size_t)nn * sizeof(Sample));
    mb->n += nn;
    if (!in_order) qsort(mb->s, (size_t)mb->n, sizeof(Sample), sample_dts_cmp);
    if (removed || !in_order) decoder_reset(mb);
    mb->ranges_dirty = true;
}

static int double_cmp(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static bool demux_media(MediaBuffer *mb, const uint8_t *data, size_t len, double offset)
{
    MemReader rd = { mb->init, mb->init_len, data, len, 0 };
    AVFormatContext *fmt = open_demux(mb, &rd);
    if (!fmt) return false;
    int si = pick_stream(fmt);
    if (si < 0) { close_demux(fmt); return false; }
    if (!mb->par) take_stream_info(mb, fmt, si);
    AVRational tb = fmt->streams[si]->time_base;
    double fallback_dur = mb->kind == MEDIA_KIND_VIDEO ? 1.0 / 30.0 : 0.02;

    Sample *ns = NULL;
    int nn = 0, ncap = 0;
    AVPacket *pkt = av_packet_alloc();
    while (pkt && av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == si && pkt->size > 0) {
            if (nn == ncap) {
                ncap = ncap ? ncap * 2 : 128;
                Sample *t = realloc(ns, (size_t)ncap * sizeof(Sample));
                if (!t) { av_packet_unref(pkt); break; }
                ns = t;
            }
            int64_t pts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
            int64_t dts = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pts;
            Sample *s = &ns[nn];
            s->pts = (double)pts * av_q2d(tb) + offset;
            s->dts = (double)dts * av_q2d(tb) + offset;
            s->dur = pkt->duration > 0 ? (double)pkt->duration * av_q2d(tb) : 0.0;
            s->key = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
            s->data = malloc((size_t)pkt->size + AV_INPUT_BUFFER_PADDING_SIZE);
            if (s->data) {
                memcpy(s->data, pkt->data, (size_t)pkt->size);
                memset(s->data + pkt->size, 0, AV_INPUT_BUFFER_PADDING_SIZE);
                s->size = pkt->size;
                nn++;
            }
        }
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    close_demux(fmt);
    /* Durations the container left out: the gap to the next sample. */
    double *order = nn ? malloc((size_t)nn * sizeof(double)) : NULL;
    if (order) {
        for (int i = 0; i < nn; i++) order[i] = ns[i].pts;
        qsort(order, (size_t)nn, sizeof(double), double_cmp);
    }
    for (int i = 0; order && i < nn; i++) {
        if (ns[i].dur > 0.0) continue;
        /* (the first presentation time past this one) */
        int lo = 0, hi = nn;
        while (lo < hi) {
            int mid = lo + (hi - lo) / 2;
            if (order[mid] > ns[i].pts + 1e-9) hi = mid; else lo = mid + 1;
        }
        double next = lo < nn ? order[lo] : 1e300;
        ns[i].dur = next < 1e299 && next - ns[i].pts < 1.0 ? next - ns[i].pts : fallback_dur;
    }
    free(order);
    pthread_mutex_lock(&mb->mu);
    add_samples(mb, ns, nn);
    pthread_mutex_unlock(&mb->mu);
    free(ns);
    return true;
}

/* ---- public ---- */

MediaBuffer *media_buffer_create(const char *mime)
{
    MediaBuffer *mb = calloc(1, sizeof(*mb));
    if (!mb) return NULL;
    mb->webm = mime && str_has_ci(mime, "webm");
    if (mime && strncasecmp(mime, "video", 5) == 0) mb->kind = MEDIA_KIND_VIDEO;
    else if (mime && strncasecmp(mime, "audio", 5) == 0) mb->kind = MEDIA_KIND_AUDIO;
    mb->next_feed = -1;
    pthread_mutex_init(&mb->mu, NULL);
    pthread_cond_init(&mb->wake, NULL);
    pthread_cond_init(&mb->ready, NULL);
    mb->want = INT64_MIN;
    mb->shown = -1;
    for (int i = 0; i < VSLOTS; i++) mb->slot[i].pts = INT64_MIN;
    return mb;
}

static void decoder_free(MediaBuffer *mb)
{
    if (mb->dec) avcodec_free_context(&mb->dec);
    if (mb->frame) av_frame_free(&mb->frame);
    if (mb->sws) { sws_freeContext(mb->sws); mb->sws = NULL; }
    mb->next_feed = -1;
}

/* Stop the worker and wait for it (JS thread): the decoder is then free to
 * change, and the slots to go. */
static void worker_stop(MediaBuffer *mb)
{
    if (!mb->worker_on) return;
    pthread_mutex_lock(&mb->mu);
    mb->stop = true;
    pthread_cond_broadcast(&mb->wake);
    pthread_mutex_unlock(&mb->mu);
    pthread_join(mb->worker, NULL);
    mb->worker_on = false;
    mb->stop = false;
}

static void slots_clear(MediaBuffer *mb)
{
    for (int i = 0; i < VSLOTS; i++) mb->slot[i].pts = INT64_MIN;
    mb->shown = -1;
}

void media_buffer_destroy(MediaBuffer *mb)
{
    if (!mb) return;
    if (g_media_buffer_destroy_hook) g_media_buffer_destroy_hook(mb);   /* (the video thread lets go of it first) */
    worker_stop(mb);
    for (int i = 0; i < mb->n; i++) free(mb->s[i].data);
    free(mb->s);
    free(mb->init);
    free(mb->pending);
    free(mb->ranges);
    for (int i = 0; i < VSLOTS; i++) { free(mb->slot[i].rgba); if (mb->slot[i].yuv) av_frame_free(&mb->slot[i].yuv); }
    if (mb->sws_late) sws_freeContext(mb->sws_late);
    decoder_free(mb);
    pthread_mutex_destroy(&mb->mu);
    pthread_cond_destroy(&mb->wake);
    pthread_cond_destroy(&mb->ready);
    if (mb->par) avcodec_parameters_free(&mb->par);
    free(mb);
}

bool media_buffer_load_whole(MediaBuffer *mb, const uint8_t *data, size_t len)
{
    if (!mb || !data || !len) return false;
    /* (the file is its own initialization: nothing goes before it) */
    free(mb->init);
    mb->init = malloc(1);
    mb->init_len = 0;
    /* (a file of a codec this build has no decoder for can't be played) */
    return mb->init && demux_media(mb, data, len, 0.0) && mb->par && avcodec_find_decoder(mb->par->codec_id);
}

/* WebM: the complete blocks of a cluster still arriving, demuxed now as a cluster of their own (its Timecode and
 * those blocks), so that a stream of long clusters has samples as they come, as browsers' stream parsers do:
 * YouTube's audio clusters are 10 s (~140 KB), and the first one had to arrive whole before the audio had any
 * samples and the video could play.  pos: where a cluster that does not end in buf may start, or (in_cluster)
 * where its next child does.  Returns how much of buf is taken.  CYBER_WEBM_PARTIAL=0: whole clusters only. */
static bool webm_partial_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("CYBER_WEBM_PARTIAL"); on = !(e && e[0] == '0'); }
    return on;
}

static size_t webm_cluster_part(MediaBuffer *mb, const uint8_t *buf, size_t n, size_t pos, double offset, bool *ok)
{
    uint64_t id, size;
    bool unk;
    if (!mb->in_cluster) {
        int h = pos < n ? ebml_elem(buf + pos, n - pos, &id, &size, &unk) : 0;
        if (!h || id != EBML_CLUSTER || unk || pos + h + size <= n) return pos;
        mb->in_cluster = true;
        mb->cluster_left = size;
        mb->cluster_tc_len = 0;
        pos += (size_t)h;
    }
    size_t start = pos, end = pos;
    uint64_t left = mb->cluster_left;
    bool tc_here = false;
    while (end < n && left > 0) {
        int h = ebml_elem(buf + end, n - end, &id, &size, &unk);
        if (!h || unk || end + h + size > n || (uint64_t)h + size > left) break;
        if (id == 0xE7 && (size_t)h + size <= sizeof mb->cluster_tc) {
            memcpy(mb->cluster_tc, buf + end, (size_t)h + (size_t)size);
            mb->cluster_tc_len = h + (int)size;
            tc_here = true;
        }
        end += (size_t)h + (size_t)size;
        left -= (uint64_t)h + size;
    }
    if (end == start)
        return start;
    if (!mb->cluster_tc_len || !mb->init) {
        /* (no timecode to place them by: not taken; a cluster without one is not one this can split) */
        mb->in_cluster = false;
        return start;
    }
    size_t tc = tc_here ? 0 : (size_t)mb->cluster_tc_len, body = tc + (end - start);
    uint8_t *c = malloc(12 + body);
    if (c) {
        c[0] = 0x1F; c[1] = 0x43; c[2] = 0xB6; c[3] = 0x75;
        c[4] = 0x01;                                    /* (an 8-byte size) */
        for (int i = 0; i < 7; i++) c[5 + i] = (uint8_t)(body >> (8 * (6 - i)));
        if (tc) memcpy(c + 12, mb->cluster_tc, tc);
        memcpy(c + 12 + tc, buf + start, end - start);
        if (!demux_media(mb, c, 12 + body, offset)) *ok = false;
        free(c);
    }
    mb->cluster_left = left;
    if (left == 0) mb->in_cluster = false;
    return end;
}

bool media_buffer_append(MediaBuffer *mb, const uint8_t *data, size_t len, double offset)
{
    if (!mb || !data || !len) return true;
    /* (CYBER_MSE_DUMP=<dir>: each buffer's appended bytes, one file per buffer, in order) */
    {
        static const char *dd = (const char *)1;
        if (dd == (const char *)1) dd = getenv("CYBER_MSE_DUMP");
        if (dd && dd[0]) {
            char path[512];
            snprintf(path, sizeof path, "%s/mse_%p_%s.bin", dd, (void *)mb, mb->kind == MEDIA_KIND_VIDEO ? "v" : "a");
            FILE *fp = fopen(path, "ab");
            if (fp) { fwrite(data, 1, len, fp); fclose(fp); }
        }
    }
    uint8_t *buf0 = realloc(mb->pending, mb->pending_len + len);
    if (!buf0) return false;
    memcpy(buf0 + mb->pending_len, data, len);
    size_t n = mb->pending_len + len;
    mb->pending = NULL;
    mb->pending_len = 0;
    uint8_t *buf = buf0;
    bool ok = true;

    /* (the rest of a cluster begun in an earlier append first: what follows it is framed as usual) */
    if (mb->webm && mb->in_cluster) {
        size_t took = webm_cluster_part(mb, buf, n, 0, offset, &ok);
        if (mb->in_cluster) {
            if (took < n) {
                mb->pending_len = n - took;
                mb->pending = malloc(mb->pending_len);
                if (mb->pending) memcpy(mb->pending, buf + took, mb->pending_len);
                else mb->pending_len = 0;
            }
            free(buf0);
            return ok;
        }
        buf += took;
        n -= took;
    }

    size_t init_end, mbeg, mend;
    if (mb->webm) frame_webm(buf, n, &init_end, &mbeg, &mend);
    else frame_mp4(buf, n, &init_end, &mbeg, &mend);

    if (init_end) {
        free(mb->init);
        mb->init = malloc(init_end);
        if (mb->init) {
            memcpy(mb->init, buf, init_end);
            mb->init_len = init_end;
            /* a new stream: the worker's decoder and frames go */
            mb->in_cluster = false;
            worker_stop(mb);
            decoder_free(mb);
            slots_clear(mb);
            read_init(mb);
        }
    }
    size_t keep_from = mend ? mend : init_end;
    if (mend > mbeg && mb->init) ok = demux_media(mb, buf + mbeg, mend - mbeg, offset);
    if (mb->webm && webm_partial_on() && mb->init && keep_from < n)
        keep_from = webm_cluster_part(mb, buf, n, keep_from, offset, &ok);
    if (keep_from < n) {
        mb->pending_len = n - keep_from;
        mb->pending = malloc(mb->pending_len);
        if (mb->pending) memcpy(mb->pending, buf + keep_from, mb->pending_len);
        else mb->pending_len = 0;
    }
    free(buf0);
    return ok;
}

void media_buffer_reset_parser(MediaBuffer *mb)
{
    if (!mb) return;
    free(mb->pending);
    mb->pending = NULL;
    mb->pending_len = 0;
    mb->in_cluster = false;
}

void media_buffer_remove(MediaBuffer *mb, double start, double end)
{
    if (!mb || end <= start) return;
    pthread_mutex_lock(&mb->mu);
    int w = 0;
    for (int i = 0; i < mb->n; i++) {
        if (mb->s[i].pts >= start && mb->s[i].pts < end) { free(mb->s[i].data); continue; }
        mb->s[w++] = mb->s[i];
    }
    if (w != mb->n) {
        mb->n = w;
        mb->ranges_dirty = true;
        decoder_reset(mb);
    }
    pthread_mutex_unlock(&mb->mu);
}

static int range_cmp(const void *a, const void *b)
{
    double x = ((const MediaRange *)a)->start, y = ((const MediaRange *)b)->start;
    return x < y ? -1 : x > y;
}

static void rebuild_ranges(MediaBuffer *mb)
{
    free(mb->ranges);
    mb->ranges = NULL;
    mb->nranges = 0;
    mb->ranges_dirty = false;
    if (mb->n == 0) return;
    MediaRange *r = malloc((size_t)mb->n * sizeof(MediaRange));
    if (!r) return;
    for (int i = 0; i < mb->n; i++) { r[i].start = mb->s[i].pts; r[i].end = mb->s[i].pts + mb->s[i].dur; }
    qsort(r, (size_t)mb->n, sizeof(MediaRange), range_cmp);
    /* Samples closer than this join (frame-duration jitter, B-frame order). */
    const double gap = 0.1;
    int k = 0;
    for (int i = 1; i < mb->n; i++) {
        if (r[i].start <= r[k].end + gap) { if (r[i].end > r[k].end) r[k].end = r[i].end; }
        else r[++k] = r[i];
    }
    mb->nranges = k + 1;
    mb->ranges = r;
}

int media_buffer_ranges(MediaBuffer *mb, MediaRange *out, int max)
{
    if (!mb) return 0;
    if (mb->ranges_dirty) rebuild_ranges(mb);
    int n = mb->nranges < max ? mb->nranges : max;
    if (n > 0) memcpy(out, mb->ranges, (size_t)n * sizeof(MediaRange));
    return mb->nranges < max ? mb->nranges : max;
}

bool media_buffer_has_init(const MediaBuffer *mb) { return mb && mb->init && mb->par; }

/* (a RIFF WAVE file: its format and data chunks' sizes give the duration; the samples themselves are not played, there
 * being no audio output, but the element's timeline runs over them as one sample) */
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
bool media_buffer_load_wav(MediaBuffer *mb, const uint8_t *d, size_t n)
{
    if (!mb || !d || n < 12 || memcmp(d, "RIFF", 4) || memcmp(d + 8, "WAVE", 4)) return false;
    uint32_t byte_rate = 0, data_len = 0, rate = 0;
    int channels = 0;
    bool have_data = false;
    for (size_t p = 12; p + 8 <= n; ) {
        uint32_t len = le32(d + p + 4);
        if (!memcmp(d + p, "fmt ", 4) && p + 8 + 16 <= n) {
            channels = d[p + 10] | d[p + 11] << 8;
            rate = le32(d + p + 12);
            byte_rate = le32(d + p + 16);
        } else if (!memcmp(d + p, "data", 4)) {
            data_len = len;
            if (data_len > n - p - 8) data_len = (uint32_t)(n - p - 8);
            have_data = true;
            break;
        }
        p += 8 + (size_t)len + (len & 1);
    }
    if (!have_data || !byte_rate || !channels || !rate) return false;
    free(mb->init);
    mb->init = malloc(1);
    mb->init_len = 0;
    if (!mb->par) mb->par = avcodec_parameters_alloc();
    if (!mb->par) return false;
    mb->par->codec_type = AVMEDIA_TYPE_AUDIO;
    mb->par->sample_rate = (int)rate;
    mb->kind = MEDIA_KIND_AUDIO;
    mb->duration = (double)data_len / (double)byte_rate;
    if (mb->n == mb->cap) {
        int cap = mb->cap ? mb->cap * 2 : 4;
        Sample *ns = realloc(mb->s, (size_t)cap * sizeof(Sample));
        if (!ns) return false;
        mb->s = ns;
        mb->cap = cap;
    }
    Sample *s = &mb->s[mb->n++];
    memset(s, 0, sizeof *s);
    s->pts = s->dts = 0.0;
    s->dur = mb->duration;
    s->key = true;
    mb->ranges_dirty = true;
    return true;
}
MediaKind media_buffer_kind(const MediaBuffer *mb) { return mb ? mb->kind : MEDIA_KIND_UNKNOWN; }
double media_buffer_duration(const MediaBuffer *mb) { return mb ? mb->duration : 0.0; }
void media_buffer_video_size(const MediaBuffer *mb, int *w, int *h)
{
    *w = mb ? mb->width : 0;
    *h = mb ? mb->height : 0;
}

/* ---- video decode ---- */

static int frame_get_buffer(AVCodecContext *ctx, AVFrame *f, int flags);
static bool decoder_open(MediaBuffer *mb)
{
    if (mb->dec) return true;
    if (!mb->par) return false;
    const AVCodec *codec = avcodec_find_decoder(mb->par->codec_id);
    if (!codec) return false;
    mb->dec = avcodec_alloc_context3(codec);
    if (!mb->dec) return false;
    if (avcodec_parameters_to_context(mb->dec, mb->par) < 0) { decoder_free(mb); return false; }
    mb->dec->pkt_timebase = (AVRational){ 1, 1000000 };
    /* Up to 4 decode threads (CYBER_VIDEO_THREADS): with one per core (0, ffmpeg's own pick) each frame thread
     * held its frames and their references, a 720p YouTube video's decoder ~140 MB of buffers on 12 cores. */
    {
        static int vt = -1;
        if (vt < 0) { const char *e = getenv("CYBER_VIDEO_THREADS"); vt = e ? atoi(e) : 4; }
        mb->dec->thread_count = vt;
    }
    mb->dec->opaque = mb;
    mb->dec->get_buffer2 = frame_get_buffer;
    if (avcodec_open2(mb->dec, codec, NULL) < 0) { decoder_free(mb); return false; }
    mb->frame = av_frame_alloc();
    mb->next_feed = -1;
    return mb->frame != NULL;
}

/* f as RGBA into slot v (the worker's, with *sws mb->sws; or a frame's when asked for, mb->sws_late). */
static bool frame_to_rgba(struct SwsContext **sws, const AVFrame *f, struct VFrame *v)
{
    int w = f->width, h = f->height;
    if (w <= 0 || h <= 0) return false;
    *sws = sws_getCachedContext(*sws, w, h, (enum AVPixelFormat)f->format,
                                w, h, AV_PIX_FMT_RGBA, SWS_BILINEAR, NULL, NULL, NULL);
    if (!*sws) return false;
    /* (the frame's own matrix and range: BT.709 / 601 / 2020, full or limited; to full-range RGB) */
    {
        int cs = SWS_CS_DEFAULT;
        switch (f->colorspace) {
        case AVCOL_SPC_BT709: cs = SWS_CS_ITU709; break;
        case AVCOL_SPC_BT470BG: case AVCOL_SPC_SMPTE170M: cs = SWS_CS_ITU601; break;
        case AVCOL_SPC_SMPTE240M: cs = SWS_CS_SMPTE240M; break;
        case AVCOL_SPC_FCC: cs = SWS_CS_FCC; break;
        case AVCOL_SPC_BT2020_NCL: case AVCOL_SPC_BT2020_CL: cs = SWS_CS_BT2020; break;
        default: cs = h >= 720 ? SWS_CS_ITU709 : SWS_CS_ITU601; break;   /* (untagged: by its size, as engines guess) */
        }
        int full = f->color_range == AVCOL_RANGE_JPEG || f->format == AV_PIX_FMT_YUVJ420P || f->format == AV_PIX_FMT_YUVJ444P || f->format == AV_PIX_FMT_YUVJ422P;
        sws_setColorspaceDetails(*sws, sws_getCoefficients(cs), full, sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
    }
    if (w != v->w || h != v->h || !v->rgba) {
        free(v->rgba);
        v->rgba = malloc((size_t)w * (size_t)h * 4);
        if (!v->rgba) { v->w = v->h = 0; return false; }
        v->w = w;
        v->h = h;
    }
    uint8_t *dst[4] = { v->rgba, NULL, NULL, NULL };
    int stride[4] = { w * 4, 0, 0, 0 };
    sws_scale(*sws, (const uint8_t *const *)f->data, f->linesize, 0, h, dst, stride);
    return true;
}

static int64_t frame_pts(const AVFrame *f)
{
    return f->best_effort_timestamp != AV_NOPTS_VALUE ? f->best_effort_timestamp : f->pts;
}

static bool yuv_kept(int fmt) { return fmt == AV_PIX_FMT_YUV420P || fmt == AV_PIX_FMT_YUVJ420P; }

void *(*g_media_frame_alloc)(size_t bytes);
void (*g_media_frame_free)(void *p, size_t bytes);

static void frame_mem_free(void *opaque, uint8_t *data) {
    if (g_media_frame_free) g_media_frame_free(data, (size_t)(uintptr_t)opaque);
}

/* The decoder's frame buffers (its get_buffer2, any of its threads): 8-bit 4:2:0 frames in g_media_frame_alloc's
 * memory, laid out as ffmpeg's own (its aligned size, 64-byte strides, each plane padded); else, or with no room
 * there, ffmpeg's.  (From the first frame, not once a YUV consumer comes: ffmpeg's pool keeps the buffers it made,
 * and both held a decoder's worth, ~130 MB more for github.com's video) */
static int frame_get_buffer(AVCodecContext *ctx, AVFrame *f, int flags) {
    MediaBuffer *mb = (MediaBuffer *)ctx->opaque;
    if (!mb || !g_media_frame_alloc || !yuv_kept(f->format) || f->width <= 0 || f->height <= 0)
        return avcodec_default_get_buffer2(ctx, f, flags);
    int w = f->width, h = f->height, la[AV_NUM_DATA_POINTERS];
    avcodec_align_dimensions2(ctx, &w, &h, la);
    size_t ls0 = ((size_t)w + 63) & ~(size_t)63, ls1 = ((size_t)(w + 1) / 2 + 63) & ~(size_t)63;
    size_t ch = (size_t)(h + 1) / 2, pad = 128;
    size_t o1 = (ls0 * (size_t)h + pad + 63) & ~(size_t)63;
    size_t o2 = (o1 + ls1 * ch + pad + 63) & ~(size_t)63;
    size_t total = o2 + ls1 * ch + pad;
    uint8_t *p = (uint8_t *)g_media_frame_alloc(total);
    if (!p) return avcodec_default_get_buffer2(ctx, f, flags);
    f->buf[0] = av_buffer_create(p, total, frame_mem_free, (void *)(uintptr_t)total, 0);
    if (!f->buf[0]) { g_media_frame_free(p, total); return avcodec_default_get_buffer2(ctx, f, flags); }
    f->data[0] = p;
    f->data[1] = p + o1;
    f->data[2] = p + o2;
    f->linesize[0] = (int)ls0;
    f->linesize[1] = f->linesize[2] = (int)ls1;
    f->extended_data = f->data;
    return 0;
}

static void yuv_ref_release(void *r) {
    AVBufferRef *b = (AVBufferRef *)r;
    av_buffer_unref(&b);
}

/* f into slot v (worker, mu not held): a reference to it when it is 8-bit 4:2:0, and its RGBA unless a consumer
 * takes the frames as YUV (yuv_out, read when it began). */
static bool fill_slot(MediaBuffer *mb, AVFrame *f, struct VFrame *v, bool yuv_out)
{
    v->rgba_ok = false;
    if (v->yuv) av_frame_unref(v->yuv);
    else v->yuv = av_frame_alloc();
    bool kept = v->yuv && yuv_kept(f->format) && f->width > 0 && f->height > 0 && av_frame_ref(v->yuv, f) == 0;
    if (kept && yuv_out) {
        /* (its RGBA buffer let go: 4 of them, 70 MB for github.com's 2560x1726 video) */
        free(v->rgba);
        v->rgba = NULL;
        v->w = f->width;
        v->h = f->height;
        return true;
    }
    if (!frame_to_rgba(&mb->sws, f, v)) return false;
    v->rgba_ok = true;
    return true;
}

/* Slot k's RGBA, made now if the worker didn't (mu held). */
static bool slot_rgba(MediaBuffer *mb, int k)
{
    struct VFrame *v = &mb->slot[k];
    if (v->rgba_ok) return true;
    if (!v->yuv || !v->yuv->buf[0] || !frame_to_rgba(&mb->sws_late, v->yuv, v)) return false;
    v->rgba_ok = true;
    return true;
}

/* The matrix from f's samples to RGB, as frame_to_rgba's conversion has it (its colorspace, or by its size when
 * untagged; full or limited range). */
static void yuv_matrix(const AVFrame *f, float *m)
{
    double kr = 0.2126, kb = 0.0722;
    switch (f->colorspace) {
    case AVCOL_SPC_BT709: break;
    case AVCOL_SPC_BT470BG: case AVCOL_SPC_SMPTE170M: kr = 0.299; kb = 0.114; break;
    case AVCOL_SPC_SMPTE240M: kr = 0.212; kb = 0.087; break;
    case AVCOL_SPC_FCC: kr = 0.30; kb = 0.11; break;
    case AVCOL_SPC_BT2020_NCL: case AVCOL_SPC_BT2020_CL: kr = 0.2627; kb = 0.0593; break;
    default: if (f->height < 720) { kr = 0.299; kb = 0.114; } break;
    }
    double kg = 1.0 - kr - kb;
    bool full = f->color_range == AVCOL_RANGE_JPEG || f->format == AV_PIX_FMT_YUVJ420P;
    double ys = full ? 1.0 : 255.0 / 219.0, yo = full ? 0.0 : 16.0 / 255.0;
    double cs = full ? 1.0 : 255.0 / 224.0, co = 128.0 / 255.0;
    /* (rows: r, g, b; columns: y, u, v, 1) */
    double c[3][2] = { { 0.0, 2.0 * (1.0 - kr) },
                       { -2.0 * kb * (1.0 - kb) / kg, -2.0 * kr * (1.0 - kr) / kg },
                       { 2.0 * (1.0 - kb), 0.0 } };
    for (int r = 0; r < 3; r++) {
        double cu = c[r][0] * cs, cv = c[r][1] * cs;
        m[r * 4 + 0] = (float)ys;
        m[r * 4 + 1] = (float)cu;
        m[r * 4 + 2] = (float)cv;
        m[r * 4 + 3] = (float)(-ys * yo - cu * co - cv * co);
    }
}

/* The pts (us) of the sample on screen at t: the latest one presented by
 * then, the first one when t precedes everything buffered; INT64_MIN when
 * there is none.  mu held. */
static int64_t sample_at(const MediaBuffer *mb, double t)
{
    int target = -1;
    for (int i = 0; i < mb->n; i++)
        if (mb->s[i].pts <= t + 1e-6 && (target < 0 || mb->s[i].pts > mb->s[target].pts)) target = i;
    if (target < 0)
        for (int i = 0; i < mb->n; i++) if (target < 0 || mb->s[i].pts < mb->s[target].pts) target = i;
    return target < 0 ? INT64_MIN : (int64_t)llround(mb->s[target].pts * US);
}

/* The slot holding the frame of pts want, or -1.  mu held. */
static int slot_of(const MediaBuffer *mb, int64_t want)
{
    for (int i = 0; i < VSLOTS; i++)
        if (mb->slot[i].pts != INT64_MIN && llabs(mb->slot[i].pts - want) <= 1000) return i;
    return -1;
}

/* A slot to decode into: an empty one, else the oldest frame that is not
 * shown and not the one asked for; -1 when the frames ahead fill them all.
 * mu held. */
static int slot_free(const MediaBuffer *mb)
{
    int best = -1;
    for (int i = 0; i < VSLOTS; i++) {
        if (i == mb->shown) continue;
        if (mb->slot[i].pts == INT64_MIN) return i;
        if (llabs(mb->slot[i].pts - mb->want) <= 1000) continue;
        if (mb->slot[i].pts > mb->want) continue;   /* ahead: still wanted */
        if (best < 0 || mb->slot[i].pts < mb->slot[best].pts) best = i;
    }
    return best;
}

/* A slot for the frame asked for, when slot_free has none: the frames ahead
 * filling them are the wrong ones (it rewound).  The farthest of them that is
 * not shown.  mu held. */
static int slot_for_wanted(const MediaBuffer *mb)
{
    int k = slot_free(mb);
    if (k >= 0 || slot_of(mb, mb->want) >= 0) return k;
    for (int i = 0; i < VSLOTS; i++)
        if (i != mb->shown && (k < 0 || mb->slot[i].pts > mb->slot[k].pts)) k = i;
    return k;
}

/* Frames decoded past the one asked for, still in the slots.  mu held. */
static int slots_ahead(const MediaBuffer *mb)
{
    int n = 0;
    for (int i = 0; i < VSLOTS; i++)
        if (mb->slot[i].pts != INT64_MIN && mb->slot[i].pts > mb->want + 1000) n++;
    return n;
}

/* The worker: decode toward the frame asked for, then a few past it.  The
 * decoder is fed from the samples under mu (send_packet copies the data);
 * decoding and the RGBA conversion run unlocked. */
static void *worker_main(void *arg)
{
    MediaBuffer *mb = arg;
    AVPacket *pkt = av_packet_alloc();
    AVFrame *tmp = av_frame_alloc(), *prev = av_frame_alloc();
    bool drained = false;       /* sent the end of data: no more packets until a flush */
    /* (the decoder opened here, not on the JS thread: avcodec_open2 starts
     * its frame threads, ~6 ms; github.com's hero video's, during its load) */
    bool dec_ok = decoder_open(mb);
    if (!pkt || !tmp || !prev || !dec_ok) {
        pthread_mutex_lock(&mb->mu);
        while (!mb->stop) {
            /* (every request fails: request_frame clears want_failed for a new one) */
            mb->want_failed = true;
            pthread_cond_broadcast(&mb->ready);
            pthread_cond_wait(&mb->wake, &mb->mu);
        }
        pthread_mutex_unlock(&mb->mu);
        av_packet_free(&pkt);
        av_frame_free(&tmp);
        av_frame_free(&prev);
        return NULL;
    }
    pthread_mutex_lock(&mb->mu);
    while (!mb->stop) {
        int64_t want = mb->want;
        bool have = want != INT64_MIN && slot_of(mb, want) >= 0;
        if (want == INT64_MIN || mb->want_failed || (have && (slots_ahead(mb) >= VAHEAD || slot_free(mb) < 0))) {
            pthread_cond_wait(&mb->wake, &mb->mu);
            continue;
        }
        uint64_t gen = mb->gen;
        if (!have) {
            /* From the keyframe at or before the frame asked for, unless the
               decoder is already on the way there. */
            int key = 0, target = -1;
            for (int i = 0; i < mb->n; i++)
                if (llabs((int64_t)llround(mb->s[i].pts * US) - want) <= 1000) { target = i; break; }
            for (int i = 0; target >= 0 && i <= target; i++) if (mb->s[i].key) key = i;
            if (target < 0) { mb->want_failed = true; pthread_cond_broadcast(&mb->ready); continue; }
            if (mb->reset || mb->next_feed < 0 || mb->next_feed <= key || mb->last_out_pts > want) {
                mb->reset = false;
                pthread_mutex_unlock(&mb->mu);
                avcodec_flush_buffers(mb->dec);
                pthread_mutex_lock(&mb->mu);
                mb->next_feed = key;
                mb->last_out_pts = INT64_MIN;
                drained = false;
                av_frame_unref(prev);
            }
        } else if (mb->reset) {
            /* the samples changed under frames decoded ahead: start over at
               the next request */
            mb->reset = false;
            mb->next_feed = -1;
            continue;
        }
        /* One step: a frame out, else a packet in. */
        pthread_mutex_unlock(&mb->mu);
        int r = avcodec_receive_frame(mb->dec, tmp);
        pthread_mutex_lock(&mb->mu);
        if (r == 0) {
            int64_t fp = frame_pts(tmp);
            mb->last_out_pts = fp;
            {
                static int logged;
                if (!logged && getenv("CYBER_MEDIA_LOG")) {
                    logged = 1;
                    fprintf(stderr, "[media] decoder %s: %dx%d format %d (%s), %d threads, buffers %s\n", mb->dec->codec->name,
                            tmp->width, tmp->height, tmp->format, yuv_kept(tmp->format) ? "kept as YUV" : "converted",
                            mb->dec->thread_count, tmp->buf[0] && tmp->buf[0]->size ? "" : "?");
                }
            }
            if (fp < want - 1000) {
                /* before the frame asked for: kept (by reference) in case
                   the data ends before it, when it is what shows */
                if (gen == mb->gen) {
                    av_frame_unref(prev);
                    av_frame_move_ref(prev, tmp);
                } else {
                    av_frame_unref(tmp);
                }
                continue;
            }
            /* the frame asked for, or one past it */
            int k = slot_for_wanted(mb);
            if (k >= 0) {
                struct VFrame *v = &mb->slot[k];
                v->pts = INT64_MIN;     /* being written */
                bool yo_ = mb->yuv_out && mb->frame_id - mb->rgba_seen > 2 * VSLOTS;
                pthread_mutex_unlock(&mb->mu);
                bool ok = fill_slot(mb, tmp, v, yo_);
                pthread_mutex_lock(&mb->mu);
                if (ok) {
                    v->pts = fp;
                    v->id = ++mb->frame_id;
                    pthread_cond_broadcast(&mb->ready);
                }
            }
            av_frame_unref(tmp);
            continue;
        }
        if (r == AVERROR(EAGAIN) && !drained && mb->next_feed >= 0 && mb->next_feed < mb->n) {
            const Sample *sm = &mb->s[mb->next_feed++];
            /* A copy of its data, made under the lock (a remove frees samples), sent
             * without it: with frame threads, sending waits for a free decoder thread,
             * and the JS thread's requests (media_buffer_prefetch) waited behind it. */
            if (av_new_packet(pkt, sm->size) == 0) {
                memcpy(pkt->data, sm->data, (size_t)sm->size);
                pkt->pts = (int64_t)llround(sm->pts * US);
                pkt->dts = (int64_t)llround(sm->dts * US);
                pkt->flags = sm->key ? AV_PKT_FLAG_KEY : 0;
                pthread_mutex_unlock(&mb->mu);
                avcodec_send_packet(mb->dec, pkt);
                av_packet_unref(pkt);
                pthread_mutex_lock(&mb->mu);
            }
            continue;
        }
        if (r == AVERROR(EAGAIN) && !drained && mb->next_feed >= mb->n) {
            pthread_mutex_unlock(&mb->mu);
            avcodec_send_packet(mb->dec, NULL);   /* no more data: drain */
            pthread_mutex_lock(&mb->mu);
            drained = true;
            continue;
        }
        /* end of data, or an error: the frames there are, no more (the next
           request flushes the decoder) */
        mb->next_feed = -1;
        drained = false;
        if (slot_of(mb, want) < 0) {
            /* the newest frame before it shows, as before the worker */
            int k = prev->buf[0] && gen == mb->gen ? slot_for_wanted(mb) : -1;
            if (k >= 0) {
                struct VFrame *v = &mb->slot[k];
                v->pts = INT64_MIN;
                bool yo_ = mb->yuv_out && mb->frame_id - mb->rgba_seen > 2 * VSLOTS;
                pthread_mutex_unlock(&mb->mu);
                bool ok = fill_slot(mb, prev, v, yo_);
                pthread_mutex_lock(&mb->mu);
                if (ok) {
                    v->pts = want;
                    v->id = ++mb->frame_id;
                }
            }
            av_frame_unref(prev);
            if (slot_of(mb, want) < 0) mb->want_failed = true;
            pthread_cond_broadcast(&mb->ready);
        } else {
            pthread_cond_wait(&mb->wake, &mb->mu);
        }
    }
    pthread_mutex_unlock(&mb->mu);
    av_packet_free(&pkt);
    av_frame_free(&tmp);
    av_frame_free(&prev);
    return NULL;
}

/* Ask the worker for the frame at t (starting it if needed); called with
 * mu held.  Returns the frame's pts, INT64_MIN if there is none. */
static int64_t request_frame(MediaBuffer *mb, double t)
{
    int64_t want = sample_at(mb, t);
    if (want == INT64_MIN) return INT64_MIN;
    if (want != mb->want) {
        mb->want = want;
        mb->want_failed = false;
        mb->gen++;
    }
    pthread_cond_broadcast(&mb->wake);
    return want;
}

static bool worker_start(MediaBuffer *mb)
{
    if (mb->worker_on) return true;
    if (!mb->par) return false;   /* (the decoder opens on the worker) */
    if (pthread_create(&mb->worker, NULL, worker_main, mb) != 0) return false;
    mb->worker_on = true;
    return true;
}

void media_buffer_prefetch(MediaBuffer *mb, double t)
{
    if (!mb || mb->kind != MEDIA_KIND_VIDEO || mb->n == 0 || !worker_start(mb)) return;
    pthread_mutex_lock(&mb->mu);
    request_frame(mb, t);
    pthread_mutex_unlock(&mb->mu);
}

static bool frame_at(MediaBuffer *mb, double t, const uint8_t **rgba, int *w, int *h, uint64_t *frame_id, bool wait);

bool media_buffer_frame_at(MediaBuffer *mb, double t, const uint8_t **rgba, int *w, int *h,
                           uint64_t *frame_id)
{
    return frame_at(mb, t, rgba, w, h, frame_id, true);
}

/* (as media_buffer_frame_at, but only a frame decoded already: false, the
 * worker asked for it, when it isn't; the video thread's, media_source_api.c) */
bool media_buffer_frame_ready(MediaBuffer *mb, double t, const uint8_t **rgba, int *w, int *h,
                              uint64_t *frame_id)
{
    return frame_at(mb, t, rgba, w, h, frame_id, false);
}

bool media_buffer_frame_ready_yuv(MediaBuffer *mb, double t, MediaYuv *out)
{
    if (!mb || mb->kind != MEDIA_KIND_VIDEO || mb->n == 0 || !worker_start(mb)) return false;
    out->w = 0;
    pthread_mutex_lock(&mb->mu);
    mb->yuv_out = true;
    int64_t want = request_frame(mb, t);
    int k = want == INT64_MIN ? -1 : slot_of(mb, want);
    const AVFrame *f = k >= 0 ? mb->slot[k].yuv : NULL;
    bool got = f && f->buf[0] && yuv_kept(f->format) && f->width > 0 && f->height > 0;
    if (k >= 0 && !got) out->w = -1;
    if (got) {
        mb->shown = k;
        for (int p = 0; p < 3; p++) { out->plane[p] = f->data[p]; out->stride[p] = f->linesize[p]; }
        out->w = f->width;
        out->h = f->height;
        out->id = mb->slot[k].id;
        yuv_matrix(f, out->m);
        out->ref = av_buffer_ref(f->buf[0]);
        out->release = yuv_ref_release;
        pthread_cond_broadcast(&mb->wake);   /* it may decode further ahead now */
    }
    pthread_mutex_unlock(&mb->mu);
    return got;
}


static bool frame_at(MediaBuffer *mb, double t, const uint8_t **rgba, int *w, int *h, uint64_t *frame_id, bool wait)
{
    if (!mb || mb->kind != MEDIA_KIND_VIDEO || mb->n == 0 || !worker_start(mb)) return false;
    pthread_mutex_lock(&mb->mu);
    int64_t want = request_frame(mb, t);
    if (want == INT64_MIN) { pthread_mutex_unlock(&mb->mu); return false; }
    /* Decoded ahead already, or wait for the worker. */
    int k;
    if (!wait && slot_of(mb, want) < 0) { pthread_mutex_unlock(&mb->mu); return false; }   /* (the shown one kept) */
    mb->shown = -1;
    while ((k = slot_of(mb, want)) < 0 && !mb->want_failed)
        pthread_cond_wait(&mb->ready, &mb->mu);
    if (k >= 0 && !slot_rgba(mb, k)) k = -1;   /* (the worker made none: a YUV consumer's) */
    if (k >= 0) {
        mb->rgba_seen = mb->frame_id;
        mb->shown = k;
        *rgba = mb->slot[k].rgba;
        *w = mb->slot[k].w;
        *h = mb->slot[k].h;
        if (frame_id) *frame_id = mb->slot[k].id;
        pthread_cond_broadcast(&mb->wake);   /* it may decode further ahead now */
    }
    pthread_mutex_unlock(&mb->mu);
    return k >= 0;
}


/* ---- WebCodecs' decoders (browser/webcodecs.js through platform_api.c's __cyberCodec*): one ffmpeg decoder each,
 * chunks in, frames out (video I420, audio f32-planar), pts and durations passed through ---- */
struct MediaCodec {
    AVCodecContext *ctx;
    AVPacket *pkt;
    AVFrame *frm;
    struct SwsContext *sws;
    int video;
};

static enum AVCodecID codec_id_of(int video, const char *c) {
    if (!c) return AV_CODEC_ID_NONE;
    if (video) {
        if (!strncmp(c, "avc1.", 5) || !strncmp(c, "avc3.", 5)) return AV_CODEC_ID_H264;
        if (!strncmp(c, "vp09.", 5) || !strcmp(c, "vp9")) return AV_CODEC_ID_VP9;
        /* (WebCodecs' only: MSE's type check has its own list, codec_supported) */
        if (!strcmp(c, "vp8")) return AV_CODEC_ID_VP8;
        return AV_CODEC_ID_NONE;
    }
    if (!strcmp(c, "mp4a.40.2") || !strcmp(c, "mp4a.40.02") || !strcmp(c, "mp4a.40.5") || !strcmp(c, "mp4a.40.05") ||
        !strcmp(c, "mp4a.40.29") || !strcmp(c, "mp4a.67")) return AV_CODEC_ID_AAC;
    if (!strcmp(c, "opus")) return AV_CODEC_ID_OPUS;
    if (!strcmp(c, "mp3") || !strcmp(c, "mp4a.6B") || !strcmp(c, "mp4a.69") || !strcmp(c, "mp4a.40.34")) return AV_CODEC_ID_MP3;
    if (!strcmp(c, "flac")) return AV_CODEC_ID_FLAC;
    if (!strcmp(c, "vorbis")) return AV_CODEC_ID_VORBIS;
    return AV_CODEC_ID_NONE;
}

bool media_codec_supported(int video, const char *codec) {
    enum AVCodecID id = codec_id_of(video, codec);
    return id != AV_CODEC_ID_NONE && avcodec_find_decoder(id) != NULL;
}

MediaCodec *media_codec_open(int video, const char *codec, const uint8_t *extra, size_t extra_n, int rate, int channels) {
    enum AVCodecID id = codec_id_of(video, codec);
    const AVCodec *dec = id != AV_CODEC_ID_NONE ? avcodec_find_decoder(id) : NULL;
    if (!dec) return NULL;
    MediaCodec *c = (MediaCodec *)calloc(1, sizeof *c);
    if (!c) return NULL;
    c->video = video;
    c->ctx = avcodec_alloc_context3(dec);
    c->pkt = av_packet_alloc();
    c->frm = av_frame_alloc();
    if (!c->ctx || !c->pkt || !c->frm) { media_codec_close(c); return NULL; }
    if (extra && extra_n) {
        c->ctx->extradata = (uint8_t *)av_mallocz(extra_n + AV_INPUT_BUFFER_PADDING_SIZE);
        if (c->ctx->extradata) { memcpy(c->ctx->extradata, extra, extra_n); c->ctx->extradata_size = (int)extra_n; }
    }
    if (!video) {
        c->ctx->sample_rate = rate > 0 ? rate : 48000;
        av_channel_layout_default(&c->ctx->ch_layout, channels > 0 ? channels : 2);
    }
    /* (one frame in, one out: no reordering delay, no threads, errors reported, not concealed) */
    c->ctx->thread_count = 1;
    c->ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    c->ctx->err_recognition |= AV_EF_EXPLODE;
    c->ctx->pkt_timebase = (AVRational){ 1, 1000000 };
    if (avcodec_open2(c->ctx, dec, NULL) < 0) { media_codec_close(c); return NULL; }
    return c;
}

void media_codec_close(MediaCodec *c) {
    if (!c) return;
    if (c->sws) sws_freeContext(c->sws);
    av_frame_free(&c->frm);
    av_packet_free(&c->pkt);
    avcodec_free_context(&c->ctx);
    free(c);
}

void media_codec_frame_free(MediaCodecFrame *f) {
    if (!f) return;
    free(f->data);
    f->data = NULL;
    f->size = 0;
}

static float codec_sample(const AVFrame *f, int ch, int i) {
    int nc = f->ch_layout.nb_channels;
    switch (f->format) {
    case AV_SAMPLE_FMT_FLTP: return ((const float *)f->extended_data[ch])[i];
    case AV_SAMPLE_FMT_FLT: return ((const float *)f->extended_data[0])[i * nc + ch];
    case AV_SAMPLE_FMT_S16P: return ((const int16_t *)f->extended_data[ch])[i] / 32768.0f;
    case AV_SAMPLE_FMT_S16: return ((const int16_t *)f->extended_data[0])[i * nc + ch] / 32768.0f;
    case AV_SAMPLE_FMT_S32P: return (float)(((const int32_t *)f->extended_data[ch])[i] / 2147483648.0);
    case AV_SAMPLE_FMT_S32: return (float)(((const int32_t *)f->extended_data[0])[i * nc + ch] / 2147483648.0);
    case AV_SAMPLE_FMT_DBLP: return (float)((const double *)f->extended_data[ch])[i];
    case AV_SAMPLE_FMT_DBL: return (float)((const double *)f->extended_data[0])[i * nc + ch];
    case AV_SAMPLE_FMT_U8P: return (((const uint8_t *)f->extended_data[ch])[i] - 128) / 128.0f;
    case AV_SAMPLE_FMT_U8: return (((const uint8_t *)f->extended_data[0])[i * nc + ch] - 128) / 128.0f;
    default: return 0.0f;
    }
}

/* (the decoder's frame as an output: false when it can't be made) */
static bool codec_take(MediaCodec *c, MediaCodecFrame *o) {
    AVFrame *f = c->frm;
    memset(o, 0, sizeof *o);
    o->video = c->video;
    o->pts = f->pts;
    o->duration = f->duration;
    if (!c->video) {
        int nc = f->ch_layout.nb_channels, n = f->nb_samples;
        if (nc <= 0 || n <= 0) return false;
        o->rate = f->sample_rate;
        o->channels = nc;
        o->frames = n;
        o->size = (size_t)nc * (size_t)n * sizeof(float);
        float *d = (float *)malloc(o->size);
        if (!d) return false;
        for (int ch = 0; ch < nc; ch++)
            for (int i = 0; i < n; i++) d[(size_t)ch * n + i] = codec_sample(f, ch, i);
        o->data = (uint8_t *)d;
        return true;
    }
    int w = f->width, h = f->height;
    if (w <= 0 || h <= 0) return false;
    int cw = (w + 1) / 2, ch = (h + 1) / 2;
    o->width = w;
    o->height = h;
    o->size = (size_t)w * h + 2 * (size_t)cw * ch;
    uint8_t *d = (uint8_t *)malloc(o->size);
    if (!d) return false;
    uint8_t *planes[3] = { d, d + (size_t)w * h, d + (size_t)w * h + (size_t)cw * ch };
    int strides[3] = { w, cw, cw };
    if (f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P) {
        for (int p = 0; p < 3; p++) {
            int pw = p ? cw : w, ph = p ? ch : h;
            for (int y = 0; y < ph; y++) memcpy(planes[p] + (size_t)y * pw, f->data[p] + (size_t)y * f->linesize[p], (size_t)pw);
        }
    } else {
        c->sws = sws_getCachedContext(c->sws, w, h, (enum AVPixelFormat)f->format, w, h, AV_PIX_FMT_YUV420P, SWS_BILINEAR, NULL, NULL, NULL);
        if (!c->sws) { free(d); return false; }
        sws_scale(c->sws, (const uint8_t *const *)f->data, f->linesize, 0, h, planes, strides);
    }
    o->data = d;
    return true;
}

int media_codec_decode(MediaCodec *c, const uint8_t *d, size_t n, int64_t pts, int64_t dur, MediaCodecFrame *out, int max) {
    if (!c) return -1;
    int r;
    if (d) {
        av_packet_unref(c->pkt);
        if (av_new_packet(c->pkt, (int)n) < 0) return -1;
        memcpy(c->pkt->data, d, n);
        c->pkt->pts = pts;
        c->pkt->dts = AV_NOPTS_VALUE;
        c->pkt->duration = dur;
        r = avcodec_send_packet(c->ctx, c->pkt);
        av_packet_unref(c->pkt);
    } else {
        r = avcodec_send_packet(c->ctx, NULL);   /* (flush: drain what it holds) */
    }
    if (r < 0 && r != AVERROR(EAGAIN) && r != AVERROR_EOF) return -1;
    int k = 0;
    for (;;) {
        r = avcodec_receive_frame(c->ctx, c->frm);
        if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) break;
        if (r < 0) { for (int i = 0; i < k; i++) media_codec_frame_free(&out[i]); return -1; }
        bool bad = (c->frm->decode_error_flags != 0) || (c->frm->flags & AV_FRAME_FLAG_CORRUPT);
        if (!bad && k < max && codec_take(c, &out[k])) k++;
        av_frame_unref(c->frm);
        if (bad) { for (int i = 0; i < k; i++) media_codec_frame_free(&out[i]); return -1; }
    }
    if (!d) avcodec_flush_buffers(c->ctx);      /* (drained: ready for a key frame again) */
    return k;
}

/* ---- An audio buffer's sound, for a player's output (media_source_api.c's audio thread) ----
 * Its samples decoded in order from where it is read, made 48 kHz stereo float, kept until read; a read
 * not where the last one ended starts again from the sample at that time. */
#include <libswresample/swresample.h>
#include <libavutil/channel_layout.h>
struct MediaAudio {
    MediaBuffer *mb;
    AVCodecContext *dec;
    AVPacket *pkt;
    AVFrame *frm;
    SwrContext *swr;
    int swr_rate, swr_fmt;
    AVChannelLayout swr_layout;
    bool swr_on;
    float *q;                   /* decoded, interleaved stereo, from q_t on */
    int qn, qcap;
    double q_t;                 /* media time of q[0]; < -1e8: none yet */
    double next_t;              /* where the last read ended; NAN: none */
    int rate;                   /* the output's, Hz */
    double feed_pts;            /* pts of the next sample to decode; NAN: none left / reset */
    bool feed_end;              /* every sample there is fed */
};

MediaAudio *media_audio_open(MediaBuffer *mb)
{
    if (!mb || mb->kind != MEDIA_KIND_AUDIO) return NULL;
    pthread_mutex_lock(&mb->mu);
    AVCodecParameters *par = mb->par ? avcodec_parameters_alloc() : NULL;
    if (par && avcodec_parameters_copy(par, mb->par) < 0) avcodec_parameters_free(&par);
    pthread_mutex_unlock(&mb->mu);
    if (!par) return NULL;
    const AVCodec *codec = avcodec_find_decoder(par->codec_id);
    MediaAudio *a = codec ? (MediaAudio *)calloc(1, sizeof *a) : NULL;
    if (!a) { avcodec_parameters_free(&par); return NULL; }
    a->mb = mb;
    a->dec = avcodec_alloc_context3(codec);
    a->pkt = av_packet_alloc();
    a->frm = av_frame_alloc();
    bool ok = a->dec && a->pkt && a->frm && avcodec_parameters_to_context(a->dec, par) >= 0;
    avcodec_parameters_free(&par);
    if (ok) {
        a->dec->pkt_timebase = (AVRational){ 1, 1000000 };
        a->dec->thread_count = 1;
        ok = avcodec_open2(a->dec, codec, NULL) >= 0;
    }
    if (!ok) { media_audio_close(a); return NULL; }
    a->next_t = NAN;
    a->feed_pts = NAN;
    a->q_t = -1e9;
    a->rate = 48000;
    return a;
}

void media_audio_close(MediaAudio *a)
{
    if (!a) return;
    swr_free(&a->swr);
    if (a->swr_on) av_channel_layout_uninit(&a->swr_layout);
    av_frame_free(&a->frm);
    av_packet_free(&a->pkt);
    avcodec_free_context(&a->dec);
    free(a->q);
    free(a);
}

/* (the decoder's frame onto the queue, made 48 kHz stereo float) */
static void audio_take(MediaAudio *a, AVFrame *f)
{
    if (f->nb_samples <= 0 || f->sample_rate <= 0) return;
    if (!a->swr_on || a->swr_rate != f->sample_rate || a->swr_fmt != f->format || av_channel_layout_compare(&a->swr_layout, &f->ch_layout)) {
        swr_free(&a->swr);
        if (a->swr_on) av_channel_layout_uninit(&a->swr_layout);
        a->swr_on = false;
        AVChannelLayout st = AV_CHANNEL_LAYOUT_STEREO;
        if (swr_alloc_set_opts2(&a->swr, &st, AV_SAMPLE_FMT_FLT, a->rate, &f->ch_layout, (enum AVSampleFormat)f->format, f->sample_rate, 0, NULL) < 0 ||
            swr_init(a->swr) < 0) { swr_free(&a->swr); return; }
        av_channel_layout_copy(&a->swr_layout, &f->ch_layout);
        a->swr_rate = f->sample_rate;
        a->swr_fmt = f->format;
        a->swr_on = true;
    }
    int out_n = swr_get_out_samples(a->swr, f->nb_samples) + 32;
    if (a->qn + out_n > a->qcap) {
        int nc = a->qcap ? a->qcap : 8192;
        while (nc < a->qn + out_n) nc *= 2;
        float *q = (float *)realloc(a->q, (size_t)nc * 2 * sizeof(float));
        if (!q) return;
        a->q = q;
        a->qcap = nc;
    }
    if (a->qn == 0 && f->pts != AV_NOPTS_VALUE) a->q_t = (double)f->pts / US - swr_get_delay(a->swr, a->rate) / (double)a->rate;
    uint8_t *outp = (uint8_t *)(a->q + (size_t)a->qn * 2);
    int got = swr_convert(a->swr, &outp, out_n, (const uint8_t **)f->extended_data, f->nb_samples);
    if (got > 0) a->qn += got;
}

/* (the next sample to decode into the decoder, its frames onto the queue: false when there is none now) */
static bool audio_feed(MediaAudio *a)
{
    MediaBuffer *mb = a->mb;
    pthread_mutex_lock(&mb->mu);
    int i = -1;
    if (a->feed_pts == a->feed_pts)
        for (int k = 0; k < mb->n; k++) if (mb->s[k].pts >= a->feed_pts - 1e-7) { i = k; break; }
    bool have = i >= 0 && mb->s[i].size > 0;
    if (have) {
        av_packet_unref(a->pkt);
        if (av_new_packet(a->pkt, mb->s[i].size) < 0) have = false;
        else {
            memcpy(a->pkt->data, mb->s[i].data, (size_t)mb->s[i].size);
            a->pkt->pts = (int64_t)llround(mb->s[i].pts * US);
            a->pkt->dts = a->pkt->pts;
            a->pkt->duration = (int64_t)llround(mb->s[i].dur * US);
            a->feed_pts = i + 1 < mb->n ? mb->s[i + 1].pts : NAN;
            if (i + 1 < mb->n && mb->s[i + 1].pts <= mb->s[i].pts) a->feed_pts = mb->s[i].pts + 1e-6;
        }
    }
    pthread_mutex_unlock(&mb->mu);
    if (!have) return false;
    if (avcodec_send_packet(a->dec, a->pkt) < 0) { av_packet_unref(a->pkt); return true; }
    av_packet_unref(a->pkt);
    while (avcodec_receive_frame(a->dec, a->frm) >= 0) {
        audio_take(a, a->frm);
        av_frame_unref(a->frm);
    }
    return true;
}

int media_audio_read(MediaAudio *a, double t, float *out, int frames, int rate)
{
    memset(out, 0, (size_t)frames * 2 * sizeof(float));
    if (!a || frames <= 0) return 0;
    /* (another output rate: the converter made again, and the stream read again from t) */
    if (rate >= 8000 && rate != a->rate) {
        a->rate = rate;
        swr_free(&a->swr);
        if (a->swr_on) av_channel_layout_uninit(&a->swr_layout);
        a->swr_on = false;
        a->next_t = NAN;
    }
    const double R = a->rate;
    /* (where the last read ended, give or take the two clocks' drift: on from there; anywhere else: from the
     * sample at t, the decoder's state forgotten) */
    if (a->next_t == a->next_t && fabs(t - a->next_t) <= 0.06) t = a->next_t;
    else {
        /* (each one, but a stream's first: always told, at most one a second (a seek, the clocks apart, a gap)) */
        static double told_;
        if (a->next_t == a->next_t && (fabs(t - told_) > 1.0 || getenv("CYBER_AUDIO_LOG"))) {
            fprintf(stderr, "[audio] read again from %.3f s (the last read ended at %.3f)\n", t, a->next_t);
            told_ = t;
        }
        avcodec_flush_buffers(a->dec);
        if (a->swr) swr_init(a->swr);
        a->qn = 0;
        a->q_t = -1e9;
        MediaBuffer *mb = a->mb;
        pthread_mutex_lock(&mb->mu);
        a->feed_pts = NAN;
        /* (a sample before it too: AAC's and Opus's first frame out of a fresh decoder is its priming) */
        for (int k = 0; k < mb->n; k++)
            if (mb->s[k].pts + mb->s[k].dur > t) { a->feed_pts = mb->s[k > 0 ? k - 1 : 0].pts; break; }
        pthread_mutex_unlock(&mb->mu);
    }
    a->next_t = t + frames / R;
    double end = a->next_t;
    for (int guard = 0; guard < 64; guard++) {
        if (a->qn && a->q_t + a->qn / R >= end) break;
        if (!audio_feed(a)) break;
    }
    if (!a->qn) return 0;
    /* (the queue placed at t: what is before t dropped, silence where it starts later) */
    long skip = lround((t - a->q_t) * R);
    int at = 0;
    if (skip > 0) {
        if (skip >= a->qn) { a->q_t += a->qn / R; a->qn = 0; return 0; }
        memmove(a->q, a->q + (size_t)skip * 2, (size_t)(a->qn - skip) * 2 * sizeof(float));
        a->qn -= (int)skip;
        a->q_t += skip / R;
    } else if (skip < 0) {
        at = (int)(-skip < frames ? -skip : frames);
    }
    int n = a->qn < frames - at ? a->qn : frames - at;
    if (n <= 0) return 0;
    memcpy(out + (size_t)at * 2, a->q, (size_t)n * 2 * sizeof(float));
    memmove(a->q, a->q + (size_t)n * 2, (size_t)(a->qn - n) * 2 * sizeof(float));
    a->qn -= n;
    a->q_t += n / R;
    return at + n;
}

#endif /* CYBER_HAVE_FFMPEG */
