/*
 * Image cache: asynchronous fetch, early size detection, and decoding on
 * worker threads.
 *
 * Pipeline per image (one entry per URL / path / data: URL):
 *   1. queued    — a request from layout (natural size) or paint (pixels)
 *   2. fetching  — a worker downloads the bytes (or reads the file)
 *   3. sized     — the header was parsed: the natural size is published at
 *                  once, before any pixel work, so layout can size boxes
 *   4. decoding  — decoded straight to the size it is painted at: JPEG uses
 *                  libjpeg-turbo's DCT-domain scaling (1/2, 1/4, 1/8 ...),
 *                  WebP uses libwebp's scaler, SVG rasterizes at that size
 *   5. ready     — pixels published (one atomic pointer: width, height and
 *                  data always agree)
 * A later paint request at a larger size than the decoded one re-decodes
 * from the retained compressed bytes.
 *
 * Threads: a small pool of workers (fetches block on sockets; decoding runs
 * on the same worker right after its fetch).  The main thread learns about
 * progress in image_cache_process_pending(), which invokes the callbacks.
 * Pixel buffers replaced by a re-decode are freed there too, so a buffer is
 * never freed while the (main-thread) rasterizer may be reading it.
 */
#include "image_cache.h"
#include "tls_lazy.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include <math.h>
#include <stdatomic.h>
#include <time.h>
#include <pthread.h>
#include "url_utils.h"
#include "display_list.h"

#ifdef _WIN32
#include <windows.h>
#endif

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#include "svg_render.h"
#include "html_dom.h"
bool dom_store_on_owner_thread(void);   /* (dom_store.c) */

#include "turbojpeg.h"
#include "webp/decode.h"
#include "webp/demux.h"
#include "avif_decode.h"

#include "http_download.h"
#include "platform.h"
#include "cyber_env.h"
#include "cyber_profile.h"
#include "svg_filter.h"
#include "css_props.h"

#define LOG_TAG "image_cache"
#define LOG_ERROR(...) platform_log(LOG_LEVEL_ERROR, LOG_TAG, __VA_ARGS__)
#define LOG_INFO(...) platform_log(LOG_LEVEL_INFO, LOG_TAG, __VA_ARGS__)

enum {
    ST_QUEUED = 0,
    ST_FETCHING,
    ST_SIZED,       /* bytes + natural size known, no pixels yet */
    ST_DECODING,
    ST_READY,
    ST_ERROR
};

/* Pixels published as one unit so readers never see mismatched sizes. */
typedef struct ImagePixels {
    int width, height;
    uint8_t *data;      /* RGBA, top-left origin; NULL for one the GPU draws (dl) */
    uint64_t gen;       /* new for every pixels published (image_cache_generation) */
    DisplayList *dl;    /* (image_cache_put_dl: what the GPU draws, owned) */
    uint8_t *fx;        /* (image_cache_put_fx: the filter the GPU makes it with, owned; or an SVG's drawing) */
    size_t fx_len;
    int fx_type;        /* (TG_IMAGE_FX or TG_IMAGE_VEC) */
    bool p3;            /* (one the GPU draws, decoded for a display-p3 canvas: its pixels read back taken to P3) */
    bool canvas;        /* (image_cache_put_canvas: a 2D canvas's bitmap, drawn in the GPU process, changing) */
    bool opaque;        /* (every pixel's alpha 255: a video's frame, "cyber-video-frame:" keys) */
    bool gpu_only;      /* (image_cache_put_gpu: the pixels only in the GPU process, sent there by the video thread) */
    bool big;           /* (data from big_take, width * height * 4 bytes: back to it when freed) */
} ImagePixels;

/* (the last big pixel buffers freed, for the next of their size: a video's frame each page frame was a
 * fresh allocation of many MB, its pages faulted in by the copy and given back to the system after) */
enum { BIG_MIN = 4 << 20, BIG_N = 2 };
static pthread_mutex_t g_big_mu = PTHREAD_MUTEX_INITIALIZER;
static struct { uint8_t *p; size_t n; } g_big[BIG_N];
static uint8_t *big_take(size_t n)
{
    uint8_t *p = NULL;
    pthread_mutex_lock(&g_big_mu);
    for (int i = 0; i < BIG_N && !p; i++)
        if (g_big[i].p && g_big[i].n == n) { p = g_big[i].p; g_big[i].p = NULL; }
    pthread_mutex_unlock(&g_big_mu);
    return p;
}
static void big_give(uint8_t *p, size_t n)
{
    pthread_mutex_lock(&g_big_mu);
    int at = -1;
    for (int i = 0; i < BIG_N && at < 0; i++) if (!g_big[i].p) at = i;
    if (at < 0) at = 0;   /* (the oldest out: a size no longer asked for doesn't stay) */
    uint8_t *old = g_big[at].p;
    if (at == 0 && old) { g_big[0] = g_big[1]; at = 1; }
    g_big[at].p = p;
    g_big[at].n = n;
    pthread_mutex_unlock(&g_big_mu);
    free(old);
}

static _Atomic uint64_t g_pixels_gen;

typedef enum { FMT_UNKNOWN = 0, FMT_JPEG, FMT_PNG, FMT_GIF, FMT_WEBP, FMT_BMP, FMT_SVG, FMT_AVIF } ImageFormat;

static _Atomic uint64_t g_size_generation;
static _Atomic uint64_t g_shape_gen;   /* (an image's first pixels, or pixels of another size: image_cache_shape_generation) */
uint64_t image_cache_size_generation(void) { return atomic_load(&g_size_generation); }

typedef struct ImageEntry {
    char *source;
    uint64_t hash;
    _Atomic int state;
    _Atomic int nat_w, nat_h;           /* natural size, 0 = unknown */
    _Atomic int asked_unsized;          /* a layout asked and there was none */
    _Atomic unsigned dims;              /* its own width (1), height (2), ratio (4) */
    _Atomic float ratio;
    _Atomic int want_w, want_h;         /* largest requested paint size */
    _Atomic int svg_w, svg_h;           /* largest paint size asked for, natural-size requests aside */
    _Atomic(ImagePixels *) pixels;
    int decoded_full;                   /* decoded at natural size */

    /* Worker-owned until the entry is sized. */
    uint8_t *bytes;
    size_t nbytes;
    ImageFormat fmt;
    unsigned char orient;               /* (its EXIF orientation, 1..8; 0 none) */
    unsigned char p3;                   /* (a "p3:" entry: decoded to Display P3, for a display-p3 canvas) */
    char *acao;                         /* (its response's Access-Control-Allow-Origin, NULL none) */
    bool acac;                          /* (and Access-Control-Allow-Credentials: true) */

    /* Main-thread notification state (guarded by the cache mutex). */
    ImageLoadCallback callback;
    void *user_data;
    bool notify_pending;
    bool loaded_once;                   /* (its first fetch and decode done, or failed: image_cache_has_pending_load) */
    bool queued;                        /* in the work queue */
    bool working;                       /* (taken from it by a worker, not done yet) */
    bool main_decode;                   /* (waiting for the main thread to parse its filters: mq) */
    void *fdoc;                         /* (an SVG's filter document, parsed on the DOM's thread: HtmlDocument) */
    struct ImageEntry *qnext;
} ImageEntry;

struct ImageCache {
    pthread_mutex_t mu;
    pthread_cond_t work;                /* workers: queue non-empty / stop */
    pthread_cond_t progress;            /* waiters: an entry changed state */

    ImageEntry **entries;               /* handle = index; pointers are stable */
    int count, capacity;
    int *slots;                         /* open addressing: handle + 1, 0 = empty */
    int slot_mask;

    ImageEntry *qhead, *qtail;
    ImageEntry **mq;                    /* SVGs with filters, decoded by the main thread (the DOM's) */
    int nmq, capmq;
    int busy;                           /* entries queued or being worked on */
    pthread_t threads[32];
    int nthreads;
    bool stop;

    ImagePixels **retired;              /* replaced pixels, freed on the main thread */
    int nretired, capretired;

    ImageLoadCallback notify;           /* cache-wide notification */
    void *notify_ud;
};

/* ------------------------------------------------------------------------- */
/* Small helpers                                                              */
/* ------------------------------------------------------------------------- */

static uint64_t hash_str(const char *s)
{
    uint64_t h = 1469598103934665603ull;
    for (; *s; s++) { h ^= (unsigned char)*s; h *= 1099511628211ull; }
    return h ? h : 1;
}

static void pixels_free(ImagePixels *p)
{
    if (!p) return;
    if (p->big && p->data) big_give(p->data, (size_t)p->width * (size_t)p->height * 4);
    else free(p->data);
    if (p->dl) { free(p->dl->cmds); free(p->dl->masks); free(p->dl); }
    free(p->fx);
    free(p);
}

/* (pixels here for an image the GPU draws, read back when something asks for them) */
static ImageReader g_reader;
static pthread_t g_reader_thread;
void image_cache_set_reader(ImageReader reader)
{
    g_reader = reader;
    g_reader_thread = pthread_self();
}
static void srgb_to_p3(uint8_t *px, size_t count);
static pthread_mutex_t g_px_mu = PTHREAD_MUTEX_INITIALIZER;
static bool px_cpu(ImagePixels *px, int handle)
{
    if (!px) return false;
    if (px->data) return true;
    if (px->canvas || (!px->fx && !px->dl) || !g_reader || !pthread_equal(pthread_self(), g_reader_thread)) return false;
    int w = 0, h = 0;
    uint8_t *rgba = NULL;
    if (!g_reader(handle, &w, &h, &rgba) || w != px->width || h != px->height) { free(rgba); return false; }
    if (px->p3) srgb_to_p3(rgba, (size_t)w * h);
    pthread_mutex_lock(&g_px_mu);
    if (!px->data) px->data = rgba;
    else free(rgba);
    pthread_mutex_unlock(&g_px_mu);
    return true;
}

static void cond_wait_ms(pthread_cond_t *c, pthread_mutex_t *m, int ms)
{
#ifdef _WIN32
    SleepConditionVariableSRW(c, m, (DWORD)ms, 0);
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    pthread_cond_timedwait(c, m, &ts);
#endif
}

/* Decode a base64-encoded string into newly allocated binary data. */
static uint8_t *base64_decode(const char *in, size_t in_len, size_t *out_len)
{
    static signed char tab[256];
    static int init = 0;
    if (!init) {
        memset(tab, -1, sizeof(tab));
        const char *b = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; b[i]; i++) tab[(unsigned char)b[i]] = (signed char)i;
        tab['-'] = 62; tab['_'] = 63;   /* base64url */
        init = 1;
    }
    if (!in || in_len == 0) return NULL;
    uint8_t *out = (uint8_t *)malloc((in_len / 4) * 3 + 3);
    if (!out) return NULL;
    int val = 0, valb = -8;
    size_t j = 0;
    for (size_t i = 0; i < in_len && in[i] != '='; i++) {
        int d = tab[(unsigned char)in[i]];
        if (d < 0) continue;
        val = (val << 6) + d;
        valb += 6;
        if (valb >= 0) {
            out[j++] = (uint8_t)((val >> valb) & 0xFF);
            valb -= 8;
        }
    }
    /* NUL-terminated like the percent-decoded payload: fetch() hands it to
     * JS_ParseJSON, which reads buf[len].  (The allocation has room: at most
     * 3 bytes per 4 characters, plus 2.) */
    out[j] = 0;
    *out_len = j;
    return out;
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* data: URL payload (base64 or percent-encoded).  NULL when malformed.
 * Declared in url_utils.h; fetch() uses it for data: URLs too. */
uint8_t *data_url_decode(const char *url, size_t *out_len)
{
    if (!url_is_data_url(url)) return NULL;
    const char *comma = strchr(url, ',');
    if (!comma) return NULL;
    const char *header = url + 5;
    size_t header_len = (size_t)(comma - header);
    bool base64 = header_len >= 7 && strncasecmp(header + header_len - 7, ";base64", 7) == 0;
    const char *payload = comma + 1;
    size_t n = strlen(payload);
    uint8_t *out = (uint8_t *)malloc(n + 1);
    if (!out) return NULL;
    size_t j = 0;
    for (size_t i = 0; i < n; i++) {
        if (payload[i] == '%' && i + 2 < n && hexval(payload[i + 1]) >= 0 && hexval(payload[i + 2]) >= 0) {
            out[j++] = (uint8_t)(hexval(payload[i + 1]) * 16 + hexval(payload[i + 2]));
            i += 2;
        } else {
            out[j++] = (uint8_t)payload[i];
        }
    }
    out[j] = 0;
    *out_len = j;
    /* (base64: its percent-escapes undone first, then decoded, as fetch does) */
    if (base64) {
        uint8_t *dec = base64_decode((const char *)out, j, out_len);
        free(out);
        return dec;
    }
    return out;
}

/* ------------------------------------------------------------------------- */
/* Format sniffing and natural size from the header                          */
/* ------------------------------------------------------------------------- */

static bool is_svg_document(const uint8_t *d, size_t n)
{
    if (!d || n < 5) return false;
    size_t i = 0;
    if (n >= 3 && d[0] == 0xEF && d[1] == 0xBB && d[2] == 0xBF) i = 3;
    while (i < n && isspace(d[i])) i++;
    if (i >= n || d[i] != '<') return false;
    size_t end = n - i < 4096 ? n : i + 4096;
    for (size_t j = i; j + 4 <= end; j++)
        if (memcmp(d + j, "<svg", 4) == 0) return true;
    return false;
}

static unsigned rd16be(const uint8_t *p) { return ((unsigned)p[0] << 8) | p[1]; }
static unsigned rd32be(const uint8_t *p) { return ((unsigned)p[0] << 24) | ((unsigned)p[1] << 16) | ((unsigned)p[2] << 8) | p[3]; }
static unsigned rd16le(const uint8_t *p) { return p[0] | ((unsigned)p[1] << 8); }
static unsigned rd24le(const uint8_t *p) { return p[0] | ((unsigned)p[1] << 8) | ((unsigned)p[2] << 16); }
static unsigned rd32le(const uint8_t *p) { return p[0] | ((unsigned)p[1] << 8) | ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24); }

static float svg_length(const char *v)
{
    if (!v) return 0.0f;
    char *e = NULL;
    float f = strtof(v, &e);
    if (e && *e == '%') return 0.0f;   /* (a percentage: no size of its own) */
    return f > 0.0f ? f : 0.0f;
}

/* Identify the format and read the natural size without decoding pixels. */
static ImageFormat sniff(const uint8_t *d, size_t n, int *w, int *h, unsigned *dims, float *ratio)
{
    *w = *h = 0;
    *dims = 7;
    *ratio = 0.0f;
    if (!d || n < 12) return FMT_UNKNOWN;
    if (n >= 24 && memcmp(d, "\x89PNG\r\n\x1a\n", 8) == 0) {
        *w = (int)rd32be(d + 16);
        *h = (int)rd32be(d + 20);
        return FMT_PNG;
    }
    if (memcmp(d, "GIF8", 4) == 0) {
        *w = (int)rd16le(d + 6);
        *h = (int)rd16le(d + 8);
        return FMT_GIF;
    }
    if (d[0] == 'B' && d[1] == 'M' && n >= 26) {
        *w = (int)rd32le(d + 18);
        int hh = (int)rd32le(d + 22);
        *h = hh < 0 ? -hh : hh;
        return FMT_BMP;
    }
    if (memcmp(d, "RIFF", 4) == 0 && memcmp(d + 8, "WEBP", 4) == 0) {
        int fw = 0, fh = 0;
        if (WebPGetInfo(d, n, &fw, &fh)) { *w = fw; *h = fh; }
        else if (n >= 30 && memcmp(d + 12, "VP8X", 4) == 0) {
            *w = (int)rd24le(d + 24) + 1;
            *h = (int)rd24le(d + 27) + 1;
        }
        return FMT_WEBP;
    }
    {
        int aw = 0, ah = 0;
        if (avif_probe(d, n, &aw, &ah)) { *w = aw; *h = ah; return FMT_AVIF; }
    }
    if (d[0] == 0xFF && d[1] == 0xD8) {
        /* Walk the markers to the first SOFn. */
        size_t i = 2;
        while (i + 9 < n) {
            if (d[i] != 0xFF) { i++; continue; }
            unsigned m = d[i + 1];
            if (m == 0xFF) { i++; continue; }
            if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) { i += 2; continue; }
            unsigned len = rd16be(d + i + 2);
            if ((m >= 0xC0 && m <= 0xCF) && m != 0xC4 && m != 0xC8 && m != 0xCC) {
                *h = (int)rd16be(d + i + 5);
                *w = (int)rd16be(d + i + 7);
                break;
            }
            i += 2 + len;
        }
        return FMT_JPEG;
    }
    if (is_svg_document(d, n)) {
        /* Natural size from the root element's width/height or viewBox. */
        char head[2048];
        size_t k = n < sizeof(head) - 1 ? n : sizeof(head) - 1;
        memcpy(head, d, k);
        head[k] = '\0';
        char *svg = strstr(head, "<svg");
        if (svg) {
            char *end = strchr(svg, '>');
            if (end) *end = '\0';
            char *pw = strstr(svg, " width=\"");
            if (!pw) pw = strstr(svg, " width='");
            char *ph = strstr(svg, " height=\"");
            if (!ph) ph = strstr(svg, " height='");
            float fw = pw ? svg_length(pw + 8) : 0.0f, fh = ph ? svg_length(ph + 9) : 0.0f;
            char *vb = strstr(svg, "viewBox=\"");
            if (!vb) vb = strstr(svg, "viewBox='");
            *dims = (fw > 0.0f ? 1u : 0u) | (fh > 0.0f ? 2u : 0u);
            /* (a zero length given: its size all the same, 16 and 32) */
            if (pw && fw <= 0.0f && pw[8] == '0' && !strchr("123456789.%", pw[9])) *dims |= 1u | 16u;
            if (ph && fh <= 0.0f && ph[9] == '0' && !strchr("123456789.%", ph[10])) *dims |= 2u | 32u;
            if (fw > 0.0f && fh > 0.0f) { *dims |= 4u; *ratio = fw / fh; }
            else {
                float a, b, c, e;
                if (vb && sscanf(vb + 9, "%f%*[ ,]%f%*[ ,]%f%*[ ,]%f", &a, &b, &c, &e) == 4 && c > 0 && e > 0) {
                    *dims |= 4u;
                    *ratio = c / e;
                }
            }
            if (vb && (fw <= 0.0f || fh <= 0.0f)) {
                float a, b, c, e;
                if (sscanf(vb + 9, "%f%*[ ,]%f%*[ ,]%f%*[ ,]%f", &a, &b, &c, &e) == 4 && c > 0 && e > 0) {
                    if (fw > 0.0f) fh = fw * e / c;
                    else if (fh > 0.0f) fw = fh * c / e;
                    else { fw = c; fh = e; }
                }
            }
            if (fw <= 0.0f) fw = 300.0f;   /* (the default for what it lacks) */
            if (fh <= 0.0f) fh = 150.0f;
            *w = (int)(fw + 0.5f);
            *h = (int)(fh + 0.5f);
            if (*w < 1) *w = 1;   /* (an extreme viewBox: what is left of it, not nothing) */
            if (*h < 1) *h = 1;
        }
        return FMT_SVG;
    }
    return FMT_UNKNOWN;
}

/* ------------------------------------------------------------------------- */
/* Decoders                                                                   */
/* ------------------------------------------------------------------------- */

/* Size to decode at: the smallest of the natural size and a size covering
 * the requested paint size (aspect preserved).  0 want = natural. */
static void target_size(int nw, int nh, int ww, int wh, int *tw, int *th)
{
    *tw = nw; *th = nh;
    if (nw <= 0 || nh <= 0 || ww <= 0 || wh <= 0) return;
    double s = fmax((double)ww / nw, (double)wh / nh);
    if (s >= 1.0) return;
    *tw = (int)ceil(nw * s);
    *th = (int)ceil(nh * s);
    if (*tw < 1) *tw = 1;
    if (*th < 1) *th = 1;
}

static ImagePixels *pixels_new(int w, int h)
{
    ImagePixels *p = (ImagePixels *)calloc(1, sizeof(ImagePixels));
    if (!p) return NULL;
    p->width = w;
    p->height = h;
    p->data = (uint8_t *)malloc((size_t)w * (size_t)h * 4);
    if (!p->data) { free(p); return NULL; }
    return p;
}

static ImagePixels *decode_jpeg(const uint8_t *d, size_t n, int ww, int wh)
{
    tjhandle tj = tj3Init(TJINIT_DECOMPRESS);
    if (!tj) return NULL;
    ImagePixels *px = NULL;
    if (tj3DecompressHeader(tj, d, n) == 0) {
        int w = tj3Get(tj, TJPARAM_JPEGWIDTH), h = tj3Get(tj, TJPARAM_JPEGHEIGHT);
        int tw, th;
        target_size(w, h, ww, wh, &tw, &th);
        /* DCT-domain scaling: the smallest factor that still covers the
         * target size (factors are num/8 for num = 1..16). */
        int nf = 0;
        tjscalingfactor *sf = tj3GetScalingFactors(&nf);
        tjscalingfactor best = { 1, 1 };
        int best_w = w;
        for (int i = 0; sf && i < nf; i++) {
            if (sf[i].num > sf[i].denom) continue;     /* no upscaling */
            int sw = TJSCALED(w, sf[i]), sh = TJSCALED(h, sf[i]);
            if (sw >= tw && sh >= th && sw < best_w) { best = sf[i]; best_w = sw; }
        }
        tj3SetScalingFactor(tj, best);
        int ow = TJSCALED(w, best), oh = TJSCALED(h, best);
        px = pixels_new(ow, oh);
        if (px && tj3Decompress8(tj, d, n, px->data, ow * 4, TJPF_RGBA) != 0 &&
            tj3GetErrorCode(tj) == TJERR_FATAL) {
            /* Warnings (truncated data, ...) still leave usable pixels; a
             * fatal error (e.g. CMYK) falls back to stb_image. */
            pixels_free(px);
            px = NULL;
        }
    }
    tj3Destroy(tj);
    return px;
}

/* (an animated WebP's frames composited, in order: frame k's RGBA into out (w*h*4) and its timestamp; false when none) */
static bool webp_anim_frames(const uint8_t *d, size_t n, int *w, int *h, uint8_t **frames, int *ts, int cap, int *nf)
{
    WebPData wd = { d, n };
    WebPAnimDecoderOptions o;
    if (!WebPAnimDecoderOptionsInit(&o)) return false;
    o.color_mode = MODE_RGBA;
    o.use_threads = 0;
    WebPAnimDecoder *dec = WebPAnimDecoderNew(&wd, &o);
    if (!dec) return false;
    WebPAnimInfo info;
    if (!WebPAnimDecoderGetInfo(dec, &info) || !info.canvas_width || !info.canvas_height) { WebPAnimDecoderDelete(dec); return false; }
    *w = (int)info.canvas_width; *h = (int)info.canvas_height;
    size_t fb = (size_t)*w * (size_t)*h * 4;
    int k = 0;
    while (k < cap && WebPAnimDecoderHasMoreFrames(dec)) {
        uint8_t *buf = NULL;
        int t = 0;
        if (!WebPAnimDecoderGetNext(dec, &buf, &t)) break;
        frames[k] = (uint8_t *)malloc(fb);
        if (!frames[k]) break;
        memcpy(frames[k], buf, fb);
        ts[k] = t;
        k++;
    }
    WebPAnimDecoderDelete(dec);
    *nf = k;
    return k > 0;
}

static ImagePixels *decode_webp(const uint8_t *d, size_t n, int ww, int wh)
{
    WebPDecoderConfig cfg;
    if (!WebPInitDecoderConfig(&cfg)) return NULL;
    if (WebPGetFeatures(d, n, &cfg.input) != VP8_STATUS_OK) return NULL;
    /* (animated: its first frame, as composited on its canvas) */
    if (cfg.input.has_animation) {
        uint8_t *fr[1] = { NULL };
        int ts[1], aw = 0, ah = 0, nf = 0;
        ImagePixels *ap = NULL;
        if (webp_anim_frames(d, n, &aw, &ah, fr, ts, 1, &nf) && (ap = pixels_new(aw, ah)) != NULL)
            memcpy(ap->data, fr[0], (size_t)aw * (size_t)ah * 4);
        free(fr[0]);
        return ap;
    }
    int w = cfg.input.width, h = cfg.input.height;
    int tw, th;
    target_size(w, h, ww, wh, &tw, &th);
    if (tw != w || th != h) {
        cfg.options.use_scaling = 1;
        cfg.options.scaled_width = tw;
        cfg.options.scaled_height = th;
    }
    ImagePixels *px = pixels_new(tw, th);
    if (!px) return NULL;
    cfg.output.colorspace = MODE_RGBA;
    cfg.output.is_external_memory = 1;
    cfg.output.u.RGBA.rgba = px->data;
    cfg.output.u.RGBA.stride = tw * 4;
    cfg.output.u.RGBA.size = (size_t)tw * (size_t)th * 4;
    if (WebPDecode(d, n, &cfg) != VP8_STATUS_OK) {
        pixels_free(px);
        px = NULL;
    }
    WebPFreeDecBuffer(&cfg.output);
    return px;
}

/* (an image an SVG draws from: into the cache, its handle) */
static int vec_put_image(void *ud, const uint8_t *rgba, int w, int h)
{
    (void)ud;
    ImageCache *c = display_list_get_image_cache();
    if (!c) return -1;
    uint64_t hs = 1469598103934665603ull;
    size_t n = (size_t)w * h * 4;
    for (size_t i = 0; i < n; i++) { hs ^= rgba[i]; hs *= 1099511628211ull; }
    char key[80];
    snprintf(key, sizeof key, "cyber-svgimg:%016llx:%dx%d", (unsigned long long)hs, w, h);
    return image_cache_put_rgba(c, key, w, h, rgba);
}
static __thread bool t_svg_p3;   /* (an SVG decoded for a display-p3 canvas) */
static ImagePixels *decode_svg(const uint8_t *d, size_t n, int nw, int nh, int ww, int wh, unsigned dims)
{
    float sw = 0.0f, sh = 0.0f;
    if (!svg_intrinsic_size((const char *)d, n, &sw, &sh)) sw = sh = 0.0f;
    if (sw <= 0.0f) sw = (float)nw;
    if (sh <= 0.0f) sh = (float)nh;
    if (sw <= 0.0f || sh <= 0.0f) { sw = 300.0f; sh = 150.0f; }
    /* Vectors rasterize at the paint size (crisp at any scale); the
     * "natural size" request marker means 1:1. */
    if (ww >= (1 << 20) || wh >= (1 << 20)) ww = wh = 0;
    float scale = 1.0f;
    if (ww > 0 && wh > 0) scale = fmaxf((float)ww / sw, (float)wh / sh);
    /* (the GPU's bounds for a vector image, GPU_MAX_VEC_SIDE a side and GPU_MAX_VEC_PX in all: a long sprite drawn
     * 1:1 rather than shrunk to its longest side's 4096) */
    if (sw * scale > (float)GPU_MAX_VEC_SIDE || sh * scale > (float)GPU_MAX_VEC_SIDE) scale = (float)GPU_MAX_VEC_SIDE / fmaxf(sw, sh);
    if ((double)sw * scale * sh * scale > (double)GPU_MAX_VEC_PX) scale = (float)sqrt((double)GPU_MAX_VEC_PX / ((double)sw * sh));
    int iw = (int)(sw * scale + 0.5f), ih = (int)(sh * scale + 0.5f);
    if (iw < 1) iw = 1;   /* (a sliver of a ratio: a pixel of it still, stretched where drawn) */
    if (ih < 1) ih = 1;
    /* (no ratio of its own: drawn into the size asked for, its viewport that) */
    if ((dims & 8u) && !(dims & 4u) && ww > 0 && wh > 0 && ww <= GPU_MAX_VEC_SIDE && wh <= GPU_MAX_VEC_SIDE &&
        (uint64_t)ww * wh <= GPU_MAX_VEC_PX) { iw = ww; ih = wh; }
    int ow = 0, oh = 0;
    /* (drawn by the GPU: what it draws recorded; an <img> has no color context, currentColor is black) */
    if (iw > 0 && ih > 0 && iw <= GPU_MAX_VEC_SIDE && ih <= GPU_MAX_VEC_SIDE && (uint64_t)iw * ih <= GPU_MAX_VEC_PX) {
        uint8_t *blob = NULL;
        size_t bl = 0;
        ImagePixels *px = (ImagePixels *)calloc(1, sizeof(ImagePixels));
        if (px && svg_render_vec((const char *)d, n, iw, ih, 0x000000FFu, vec_put_image, NULL, &blob, &bl, &ow, &oh)) {
            px->width = ow;
            px->height = oh;
            px->fx = blob;
            px->fx_len = bl;
            px->fx_type = TG_IMAGE_VEC;
            px->p3 = t_svg_p3;
            return px;
        }
        free(px);
    }
    {
        /* (a viewBox with no area: nothing drawn, an image all the same) */
        char head[2048];
        size_t k = n < sizeof(head) - 1 ? n : sizeof(head) - 1;
        memcpy(head, d, k);
        head[k] = 0;
        const char *vb = strstr(head, "viewBox=");
        float a = 0, b = 0, c = 1, e = 1;
        if (!vb || iw <= 0 || ih <= 0 || sscanf(vb + 9, "%f%*[ ,]%f%*[ ,]%f%*[ ,]%f", &a, &b, &c, &e) != 4 || (c > 0 && e > 0)) return NULL;
        ImagePixels *px0 = pixels_new(iw, ih);
        if (px0) memset(px0->data, 0, (size_t)iw * (size_t)ih * 4);
        return px0;
    }
}

/* (an ICC profile's tone curve, one channel: an exponent, a table, or ICC parametric; Y from X in 0..1) */
typedef struct { int kind; double p[7]; const uint8_t *tab; uint32_t n; } IccTrc;
static double icc_trc_eval(const IccTrc *t, double x)
{
    if (t->kind == 0) return x;
    if (t->kind == 1) return pow(x, t->p[0]);
    if (t->kind == 2) {   /* (a table: linear between entries) */
        double fi = x * (t->n - 1);
        uint32_t i = (uint32_t)fi;
        if (i >= t->n - 1) return ((t->tab[(t->n - 1) * 2] << 8) | t->tab[(t->n - 1) * 2 + 1]) / 65535.0;
        double v0 = ((t->tab[i * 2] << 8) | t->tab[i * 2 + 1]) / 65535.0, v1 = ((t->tab[i * 2 + 2] << 8) | t->tab[i * 2 + 3]) / 65535.0;
        return v0 + (v1 - v0) * (fi - i);
    }
    const double *p = t->p;   /* (para: g a b c d e f) */
    switch (t->kind - 10) {
    case 0: return pow(x, p[0]);
    case 1: return x >= -p[2] / p[1] ? pow(p[1] * x + p[2], p[0]) : 0;
    case 2: return x >= -p[2] / p[1] ? pow(p[1] * x + p[2], p[0]) + p[3] : p[3];
    case 3: return x >= p[4] ? pow(p[1] * x + p[2], p[0]) : p[3] * x;
    default: return x >= p[4] ? pow(p[1] * x + p[2], p[0]) + p[5] : p[3] * x + p[6];
    }
}
static uint32_t be32(const uint8_t *v) { return ((uint32_t)v[0] << 24) | ((uint32_t)v[1] << 16) | ((uint32_t)v[2] << 8) | v[3]; }
static double s15f16(const uint8_t *v) { return (int32_t)be32(v) / 65536.0; }

/* (an RGB matrix/TRC ICC profile, as a transform to sRGB: per-channel tone curves and the matrix from
 * its linear light to sRGB's; false for a profile that is sRGB already, or one not of that kind) */
/* (decoding for a display-p3 canvas: its pixels in Display P3, not sRGB; set around a "p3:" entry's decode) */
static __thread int t_icc_p3;
static __thread int t_icc_done;
static bool icc_to_srgb(const uint8_t *u, size_t il, IccTrc trc[3], double M[3][3])
{
    if (il < 132 || memcmp(u + 16, "RGB ", 4)) return false;
    uint32_t nt = be32(u + 128);
    double col[3][3];
    int got = 0;
    for (uint32_t t = 0; t < nt && 132 + (size_t)t * 12 + 12 <= il; t++) {
        const uint8_t *e = u + 132 + t * 12;
        uint32_t off = be32(e + 4), sz = be32(e + 8);
        if ((size_t)off + sz > il || sz < 12) continue;
        const uint8_t *v = u + off;
        int which = !memcmp(e, "rXYZ", 4) ? 0 : !memcmp(e, "gXYZ", 4) ? 1 : !memcmp(e, "bXYZ", 4) ? 2 : -1;
        if (which >= 0 && sz >= 20 && !memcmp(v, "XYZ ", 4)) {
            for (int c = 0; c < 3; c++) col[which][c] = s15f16(v + 8 + c * 4);
            got |= 1 << which;
            continue;
        }
        which = !memcmp(e, "rTRC", 4) ? 0 : !memcmp(e, "gTRC", 4) ? 1 : !memcmp(e, "bTRC", 4) ? 2 : -1;
        if (which < 0) continue;
        IccTrc *tr = &trc[which];
        if (!memcmp(v, "curv", 4)) {
            uint32_t cnt = be32(v + 8);
            if (cnt == 0) tr->kind = 0;
            else if (cnt == 1) { tr->kind = 1; tr->p[0] = ((v[12] << 8) | v[13]) / 256.0; }
            else if (12 + (size_t)cnt * 2 <= sz) { tr->kind = 2; tr->tab = v + 12; tr->n = cnt; }
            else continue;
        } else if (!memcmp(v, "para", 4)) {
            int ft = (v[8] << 8) | v[9];
            static const int np[5] = { 1, 3, 4, 5, 7 };
            if (ft > 4 || 12 + (size_t)np[ft] * 4 > sz) continue;
            tr->kind = 10 + ft;
            for (int k = 0; k < np[ft]; k++) tr->p[k] = s15f16(v + 12 + k * 4);
        } else continue;
        got |= 8 << which;
    }
    if (got != 63) return false;
    /* (sRGB's primaries, D50 adapted, as an sRGB profile gives them: XYZ to sRGB linear their inverse; Display P3's for a p3 decode) */
    static const double S_srgb[3][3] = { { 0.4360747, 0.3850649, 0.1430804 }, { 0.2225045, 0.7168786, 0.0606169 }, { 0.0139322, 0.0971045, 0.7141733 } };
    static const double S_p3[3][3] = { { 0.5151187, 0.2919778, 0.1571035 }, { 0.2411892, 0.6922441, 0.0665668 }, { -0.0010505, 0.0418791, 0.7840713 } };
    const double (*S)[3] = t_icc_p3 ? S_p3 : S_srgb;
    double det = S[0][0] * (S[1][1] * S[2][2] - S[1][2] * S[2][1]) - S[0][1] * (S[1][0] * S[2][2] - S[1][2] * S[2][0]) + S[0][2] * (S[1][0] * S[2][1] - S[1][1] * S[2][0]);
    double I[3][3] = {
        { (S[1][1] * S[2][2] - S[1][2] * S[2][1]) / det, (S[0][2] * S[2][1] - S[0][1] * S[2][2]) / det, (S[0][1] * S[1][2] - S[0][2] * S[1][1]) / det },
        { (S[1][2] * S[2][0] - S[1][0] * S[2][2]) / det, (S[0][0] * S[2][2] - S[0][2] * S[2][0]) / det, (S[0][2] * S[1][0] - S[0][0] * S[1][2]) / det },
        { (S[1][0] * S[2][1] - S[1][1] * S[2][0]) / det, (S[0][1] * S[2][0] - S[0][0] * S[2][1]) / det, (S[0][0] * S[1][1] - S[0][1] * S[1][0]) / det } };
    double dev = 0;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) {
            M[i][j] = I[i][0] * col[j][0] + I[i][1] * col[j][1] + I[i][2] * col[j][2];
            dev += fabs(M[i][j] - (i == j));
        }
    /* (an sRGB profile: its curves sRGB's within a little at a few points, and its matrix the identity) */
    if (dev < 0.02) {
        bool same = true;
        for (int c = 0; c < 3 && same; c++)
            for (int k = 1; k < 8 && same; k++) {
                double x = k / 8.0, sr = x <= 0.04045 ? x / 12.92 : pow((x + 0.055) / 1.055, 2.4);
                if (fabs(icc_trc_eval(&trc[c], x) - sr) > 0.004) same = false;
            }
        if (same) { t_icc_done = 1; return false; }   /* (already in the space asked for: nothing to do, and nothing more) */
    }
    return true;
}

/* (a PNG's iCCP profile, decompressed: NULL when it has none, or it is past its first IDAT) */
static uint8_t *png_iccp(const uint8_t *d, size_t n, int *il)
{
    if (n < 8 || memcmp(d, "\x89PNG\r\n\x1a\n", 8)) return NULL;
    size_t p = 8;
    while (p + 12 <= n) {
        uint32_t len = be32(d + p);
        const uint8_t *ty = d + p + 4, *cd = d + p + 8;
        if (p + 12 + (size_t)len > n) return NULL;
        if (!memcmp(ty, "IDAT", 4)) return NULL;
        if (!memcmp(ty, "iCCP", 4)) {
            size_t k = 0;
            while (k < len && k < 80 && cd[k]) k++;
            if (k + 2 >= len || cd[k + 1] != 0) return NULL;   /* (name, nul, method 0: zlib) */
            return (uint8_t *)stbi_zlib_decode_malloc((const char *)cd + k + 2, (int)(len - k - 2), il);
        }
        p += 12 + (size_t)len;
    }
    return NULL;
}

/* (a JPEG's APP2 ICC_PROFILE, one chunk only: a copy; NULL else) */
static uint8_t *jpeg_icc(const uint8_t *d, size_t n, int *il)
{
    if (n < 4 || d[0] != 0xFF || d[1] != 0xD8) return NULL;
    size_t p = 2;
    while (p + 4 <= n && d[p] == 0xFF) {
        uint8_t m = d[p + 1];
        if (m == 0xDA || m == 0xD9) break;
        size_t len = ((size_t)d[p + 2] << 8) | d[p + 3];
        if (p + 2 + len > n) break;
        if (m == 0xE2 && len > 16 && !memcmp(d + p + 4, "ICC_PROFILE\0", 12) && d[p + 17] == 1) {
            uint8_t *c = (uint8_t *)malloc(len - 16);
            if (!c) return NULL;
            memcpy(c, d + p + 18, len - 16);
            *il = (int)(len - 16);
            return c;
        }
        p += 2 + len;
    }
    return NULL;
}

/* (decoded pixels in an embedded profile's space, to sRGB: through its curves and matrix, clipped) */
static void icc_convert(const uint8_t *d, size_t n, uint8_t *px, size_t count)
{
    int il = 0;
    uint8_t *icc = png_iccp(d, n, &il);
    if (!icc) icc = jpeg_icc(d, n, &il);
    if (!icc) return;
    IccTrc trc[3];
    double M[3][3];
    memset(trc, 0, sizeof trc);
    if (icc_to_srgb(icc, (size_t)il, trc, M)) {
        t_icc_done = 1;
        static uint8_t enc[4097];
        static bool enc_ok = false;
        if (!enc_ok) {
            for (int k = 0; k <= 4096; k++) {
                double x = k / 4096.0, e = x <= 0.0031308 ? x * 12.92 : 1.055 * pow(x, 1 / 2.4) - 0.055;
                enc[k] = (uint8_t)lround(e * 255);
            }
            enc_ok = true;
        }
        double lin[3][256];
        for (int c = 0; c < 3; c++)
            for (int k = 0; k < 256; k++) lin[c][k] = icc_trc_eval(&trc[c], k / 255.0);
        for (size_t q = 0; q < count; q++) {
            uint8_t *pp = px + q * 4;
            double r = lin[0][pp[0]], g = lin[1][pp[1]], b = lin[2][pp[2]];
            for (int i = 0; i < 3; i++) {
                double v = M[i][0] * r + M[i][1] * g + M[i][2] * b;
                v = v < 0 ? 0 : v > 1 ? 1 : v;
                pp[i] = enc[(int)lround(v * 4096)];
            }
        }
    }
    free(icc);
}

/* (sRGB pixels in Display P3: through linear light, the D65 matrix; the same transfer curve) */
static void srgb_to_p3(uint8_t *px, size_t count)
{
    static double dec[256];
    static uint8_t enc[4097];
    static bool ok = false;
    if (!ok) {
        for (int k = 0; k < 256; k++) { double x = k / 255.0; dec[k] = x <= 0.04045 ? x / 12.92 : pow((x + 0.055) / 1.055, 2.4); }
        for (int k = 0; k <= 4096; k++) { double x = k / 4096.0, e = x <= 0.0031308 ? x * 12.92 : 1.055 * pow(x, 1 / 2.4) - 0.055; enc[k] = (uint8_t)lround(e * 255); }
        ok = true;
    }
    static const double M[3][3] = { { 0.8224621, 0.1775380, 0.0 }, { 0.0331941, 0.9668058, 0.0 }, { 0.0170827, 0.0723974, 0.9105199 } };
    for (size_t q = 0; q < count; q++) {
        uint8_t *p = px + q * 4;
        double r = dec[p[0]], g = dec[p[1]], b = dec[p[2]];
        for (int i = 0; i < 3; i++) {
            double v = M[i][0] * r + M[i][1] * g + M[i][2] * b;
            v = v < 0 ? 0 : v > 1 ? 1 : v;
            p[i] = enc[(int)lround(v * 4096)];
        }
    }
}

static ImagePixels *decode_stb(const uint8_t *d, size_t n)
{
    int w = 0, h = 0, ch = 0;
    uint8_t *data = stbi_load_from_memory(d, (int)n, &w, &h, &ch, 4);
    if (!data) return NULL;
    icc_convert(d, n, data, (size_t)w * (size_t)h);
    ImagePixels *px = (ImagePixels *)calloc(1, sizeof(ImagePixels));
    if (!px) { stbi_image_free(data); return NULL; }
    px->width = w;
    px->height = h;
    px->data = data;    /* stb allocates with malloc */
    return px;
}

/* (EXIF orientation from a TIFF block: tag 0x0112 of IFD0; 0 none) */
static int tiff_orientation(const uint8_t *t, size_t n)
{
    if (n < 8) return 0;
    bool le = t[0] == 'I' && t[1] == 'I';
    if (!le && !(t[0] == 'M' && t[1] == 'M')) return 0;
#define RD16(p) (le ? (unsigned)((p)[0] | ((p)[1] << 8)) : (unsigned)(((p)[0] << 8) | (p)[1]))
#define RD32(p) (le ? ((uint32_t)(p)[0] | ((uint32_t)(p)[1] << 8) | ((uint32_t)(p)[2] << 16) | ((uint32_t)(p)[3] << 24)) \
                    : (((uint32_t)(p)[0] << 24) | ((uint32_t)(p)[1] << 16) | ((uint32_t)(p)[2] << 8) | (uint32_t)(p)[3]))
    uint32_t off = RD32(t + 4);
    if (off + 2 > n) return 0;
    unsigned cnt = RD16(t + off);
    for (unsigned i = 0; i < cnt; i++) {
        size_t e = off + 2 + (size_t)i * 12;
        if (e + 12 > n) break;
        if (RD16(t + e) == 0x0112) {
            unsigned v = RD16(t + e + 8);
            return v >= 1 && v <= 8 ? (int)v : 0;
        }
    }
#undef RD16
#undef RD32
    return 0;
}

/* (an image's EXIF orientation: a JPEG's APP1 Exif, a PNG's eXIf chunk) */
static int image_orientation(const uint8_t *d, size_t n, ImageFormat fmt)
{
    if (fmt == FMT_JPEG && n > 4) {
        size_t p = 2;
        while (p + 4 <= n && d[p] == 0xFF) {
            uint8_t m = d[p + 1];
            if (m == 0xDA || m == 0xD9) break;
            size_t len = ((size_t)d[p + 2] << 8) | d[p + 3];
            if (m == 0xE1 && len >= 8 && p + 2 + len <= n && !memcmp(d + p + 4, "Exif\0\0", 6))
                return tiff_orientation(d + p + 10, len - 8);
            p += 2 + len;
        }
        return 0;
    }
    if (n > 8 && d[0] == 0x89 && d[1] == 'P') {
        size_t p = 8;
        while (p + 12 <= n) {
            size_t len = ((size_t)d[p] << 24) | ((size_t)d[p + 1] << 16) | ((size_t)d[p + 2] << 8) | d[p + 3];
            if (!memcmp(d + p + 4, "eXIf", 4) && p + 8 + len <= n) return tiff_orientation(d + p + 8, len);
            if (!memcmp(d + p + 4, "IDAT", 4)) break;
            p += 12 + len;
        }
    }
    return 0;
}

/* (pixels turned and flipped upright by an EXIF orientation) */
static ImagePixels *pixels_orient(ImagePixels *px, int o)
{
    if (!px || o <= 1 || o > 8) return px;
    int W = px->width, H = px->height;
    bool sw = o >= 5;
    int ow = sw ? H : W, oh = sw ? W : H;
    ImagePixels *q = pixels_new(ow, oh);
    if (!q) return px;
    const uint32_t *src = (const uint32_t *)px->data;
    uint32_t *dst = (uint32_t *)q->data;
    for (int y = 0; y < oh; y++)
        for (int x = 0; x < ow; x++) {
            int sx, sy;
            switch (o) {
            case 2: sx = W - 1 - x; sy = y; break;
            case 3: sx = W - 1 - x; sy = H - 1 - y; break;
            case 4: sx = x; sy = H - 1 - y; break;
            case 5: sx = y; sy = x; break;
            case 6: sx = y; sy = H - 1 - x; break;
            case 7: sx = W - 1 - y; sy = H - 1 - x; break;
            default: sx = W - 1 - y; sy = x; break;
            }
            dst[(size_t)y * ow + x] = src[(size_t)sy * W + sx];
        }
    pixels_free(px);
    return q;
}

static ImagePixels *decode_bytes(ImageEntry *e, int ww, int wh)
{
    ImagePixels *px = NULL;
    /* (an image turned on its side decodes to the other way round) */
    if (e->orient >= 5) { int t = ww; ww = wh; wh = t; }
    switch (e->fmt) {
    case FMT_JPEG: px = decode_jpeg(e->bytes, e->nbytes, ww, wh); break;
    case FMT_WEBP: px = decode_webp(e->bytes, e->nbytes, ww, wh); break;
    case FMT_AVIF: {
        /* (at its own size: the AV1 decoder has no scaled decode) */
        int aw = 0, ah = 0;
        uint8_t *rgba = avif_decode_rgba(e->bytes, e->nbytes, &aw, &ah);
        if (rgba && (px = (ImagePixels *)calloc(1, sizeof(ImagePixels))) != NULL) { px->width = aw; px->height = ah; px->data = rgba; }
        else free(rgba);
        break;
    }
    case FMT_SVG:
        /* (pixels here when they'll be changed here: a p3 one, an orientation, a filter() of it) */
        t_svg_p3 = e->p3;
        {
            extern __thread void *svg_render_given_fdoc;
            svg_render_given_fdoc = e->fdoc;
            px = decode_svg(e->bytes, e->nbytes, atomic_load(&e->nat_w),
                            atomic_load(&e->nat_h), ww, wh, atomic_load(&e->dims));
            svg_render_given_fdoc = NULL;
        }
        t_svg_p3 = false;
        break;
    default: break;
    }
    t_icc_p3 = e->p3;
    t_icc_done = 0;
    bool via_stb = false;
    if (!px && e->fmt != FMT_SVG && e->fmt != FMT_WEBP && e->fmt != FMT_AVIF) { px = decode_stb(e->bytes, e->nbytes); via_stb = px != NULL; }
    /* (a p3 decode: the profile's colors in P3, else sRGB's; the other decoders' pixels get the profile here) */
    if (px && px->data && e->p3 && !t_icc_done) {
        if (!via_stb) icc_convert(e->bytes, e->nbytes, px->data, (size_t)px->width * (size_t)px->height);
        if (!t_icc_done) srgb_to_p3(px->data, (size_t)px->width * (size_t)px->height);
    }
    t_icc_p3 = 0;
    if (px && px->data && e->orient > 1) px = pixels_orient(px, e->orient);
    return px;
}

/* (encoded bytes to RGBA at their natural size, upright, sRGB, no image entry: a threaded worker's
 * createImageBitmap, worker_thread.c; NULL when undecodable (SVG too: it has no pixels without a size); free() it) */
uint8_t *image_decode_rgba(const uint8_t *d, size_t n, int *ow, int *oh)
{
    int w = 0, h = 0;
    unsigned dims = 0;
    float ratio = 0;
    *ow = *oh = 0;
    if (!d || n < 4) return NULL;
    ImageFormat fmt = sniff(d, n, &w, &h, &dims, &ratio);
    if (fmt == FMT_SVG) return NULL;
    ImagePixels *px = NULL;
    switch (fmt) {
    case FMT_JPEG: px = decode_jpeg(d, n, 0, 0); break;
    case FMT_WEBP: px = decode_webp(d, n, 0, 0); break;
    case FMT_AVIF: {
        int aw = 0, ah = 0;
        uint8_t *rgba = avif_decode_rgba(d, n, &aw, &ah);
        if (rgba && (px = (ImagePixels *)calloc(1, sizeof(ImagePixels))) != NULL) { px->width = aw; px->height = ah; px->data = rgba; }
        else free(rgba);
        break;
    }
    default: break;
    }
    t_icc_p3 = 0;
    t_icc_done = 0;
    bool via_stb = false;
    if (!px && fmt != FMT_WEBP && fmt != FMT_AVIF) { px = decode_stb(d, n); via_stb = px != NULL; }
    (void)via_stb;
    if (px && px->data) px = pixels_orient(px, image_orientation(d, n, fmt));
    if (!px || !px->data || px->big) { if (px) pixels_free(px); return NULL; }
    uint8_t *out = px->data;
    *ow = px->width; *oh = px->height;
    px->data = NULL;
    pixels_free(px);
    return out;
}

/* ------------------------------------------------------------------------- */
/* Fetching                                                                   */
/* ------------------------------------------------------------------------- */

static bool read_file(const char *path, uint8_t **out, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return false; }
    uint8_t *b = (uint8_t *)malloc((size_t)n + 1);
    if (!b) { fclose(f); return false; }
    size_t got = fread(b, 1, (size_t)n, f);
    fclose(f);
    *out = b;
    *len = got;
    return true;
}

/* (a response header's value, malloc'ed; NULL none) */
static char *ic_header(const char *h, size_t n, const char *name)
{
    size_t nl = strlen(name);
    for (size_t i = 0; h && i + nl < n; i++) {
        if ((i == 0 || h[i - 1] == '\n') && !strncasecmp(h + i, name, nl) && h[i + nl] == ':') {
            const char *v = h + i + nl + 1;
            while (*v == ' ' || *v == '\t') v++;
            size_t l = 0;
            while (v + l < h + n && v[l] != '\r' && v[l] != '\n') l++;
            char *r = (char *)malloc(l + 1);
            if (r) { memcpy(r, v, l); r[l] = 0; }
            return r;
        }
    }
    return NULL;
}

static bool http_fetch(const char *url, uint8_t **out, size_t *len, ImageEntry *e)
{
    HttpBuffer buf = { 0 };
    char err[256] = { 0 };
    bool got = false;
    /* CDNs (notably upload.wikimedia.org) answer bursts with HTTP 429:
     * retry when the response says to (Retry-After, capped), else with
     * backoff.  Retrying sooner than asked only draws another 429. */
    unsigned int delay_ms = 0;
    for (int attempt = 0; attempt < 4 && !got; attempt++) {
        if (attempt > 0) {
            platform_sleep_ms(delay_ms);
            http_free_buffer(&buf);
            err[0] = '\0';
        }
        CP_SCOPE_CAT("image-download", "img");
        http_next_destination("image");
        got = http_get_to_memory(url, &buf, err, sizeof(err));
        if (!got && strstr(err, "429") == NULL) break;
        const char *ra = strstr(err, "retry-after ");
        int ra_s = ra ? atoi(ra + 12) : -1;
        delay_ms = ra_s >= 0 ? (unsigned int)(ra_s > 5 ? 5000 : (ra_s ? ra_s * 1000 : 200))
                             : (unsigned int)(400 * (attempt + 1) * (attempt + 1));
    }
    if (!got || !buf.data || buf.size == 0) {
        LOG_ERROR("Failed to download image %s: %s", url, err);
        http_free_buffer(&buf);
        return false;
    }
    if (buf.headers && e) {
        free(e->acao);
        e->acao = ic_header(buf.headers, buf.headers_size, "access-control-allow-origin");
        char *cr = ic_header(buf.headers, buf.headers_size, "access-control-allow-credentials");
        e->acac = cr && !strcasecmp(cr, "true");
        free(cr);
    }
    if (buf.headers) {
        /* (its Link header's preloads) */
        extern void frame_subresource_link_preloads(const char *h, size_t n, const char *base);
        for (size_t i = 0; i + 5 < buf.headers_size; i++)
            if ((buf.headers[i] == '\n' || i == 0) && !strncasecmp(buf.headers + i + (i ? 1 : 0), "link:", 5)) {
                frame_subresource_link_preloads(buf.headers, buf.headers_size, url);
                break;
            }
        free(buf.headers);
        buf.headers = NULL;
    }
    *out = (uint8_t *)buf.data;
    *len = buf.size;
    return true;
}

/* Image sources that are local paths (the harness's CYBER_LAYOUT_HTML
 * probe); a tab process reads no files. */
static bool g_local_files = true;

void image_cache_allow_local_files(bool allow)
{
    g_local_files = allow;
}

static bool flt_color(void *ud, const char *text, double *rgba)
{
    (void)ud;
    if (!css_color_parse(text, rgba)) return false;
    for (int i = 0; i < 3; i++) rgba[i] /= 255.0;
    return true;
}

/* (a filter() image's size: the largest it's painted at, the natural one until it is) */
static void flt_target(ImageEntry *e, int *tw, int *th)
{
    int ww = atomic_load(&e->want_w), wh = atomic_load(&e->want_h);
    *tw = ww > 0 && ww < 4096 ? ww : atomic_load(&e->nat_w);
    *th = wh > 0 && wh < 4096 ? wh : atomic_load(&e->nat_h);
}

/* (the same made by the GPU: the url's image an entry of its own, the filter() one
 * ops over it (TG_IMAGE_FX), the image to the size first as pixels_filter takes it;
 * NULL when the list can't be (a url() in it)) */
static ImagePixels *pixels_filter_gpu(ImageCache *c, ImagePixels *px, const char *source, int tw, int th)
{
    const char *bar = strchr(source, '|');
    char list[512];
    size_t n = bar ? (size_t)(bar - source - 9) : 0;
    if (!c || !px || !bar || n >= sizeof list || (!px->data && !(px->fx && px->fx_type == TG_IMAGE_VEC))) return NULL;
    for (size_t i = 0; i < n; i++) {
        char ch = source[9 + i];
        list[i] = ch == '[' ? '(' : ch == ']' ? ')' : ch == ';' ? ',' : ch == '_' ? ' ' : ch;
    }
    list[n] = 0;
    if (strstr(list, "url(")) return NULL;
    if (tw <= 0 || th <= 0) { tw = px->width; th = px->height; }
    if (tw > 4096 || th > 4096) return NULL;
    /* (its source: the url's image as decoded) */
    char key[96];
    uint64_t hs = hash_str(source);
    snprintf(key, sizeof key, "cyber-cbsrc:%016llx:%dx%d", (unsigned long long)hs, px->width, px->height);
    int sh = px->data ? image_cache_put_rgba(c, key, px->width, px->height, px->data)
                      : image_cache_put_vec(c, key, px->width, px->height, px->fx, px->fx_len);
    if (sh < 0) return NULL;
    SvgFilterEnv env;
    memset(&env, 0, sizeof env);
    env.color = flt_color;
    env.current[3] = 1.0;
    float box[4] = { 0, 0, (float)tw, (float)th };
    SvgFxProg *P = (SvgFxProg *)malloc(sizeof(SvgFxProg));
    if (!P) return NULL;
    ImagePixels *out = NULL;
    if (svg_filter_compile(&env, list, box, 16.0f, tw, th, P) && P->nops + 1 <= TG_FX_MAX_OPS) {
        /* (op 0 the source at the size; the list's ops after it, their source that) */
        TLS_LAZY(TgFxOp, ops, TG_FX_MAX_OPS);
        memset(&ops[0], 0, sizeof ops[0]);
        ops[0].op = TG_FX_IMAGE;
        ops[0].in1 = TG_FX_IN_IMAGE | (uint32_t)sh;
        ops[0].in2 = TG_FX_IN_NONE;
        ops[0].sub[2] = (float)tw; ops[0].sub[3] = (float)th;
        ops[0].p[2] = (float)tw; ops[0].p[3] = (float)th;
        for (int k = 0; k < P->nops; k++) {
            TgFxOp o = P->ops[k];
            uint32_t *ins[2] = { &o.in1, &o.in2 };
            for (int q = 0; q < 2; q++) {
                if (*ins[q] == TG_FX_IN_SOURCE) *ins[q] = TG_FX_IN_RESULT;
                else if (*ins[q] >= TG_FX_IN_RESULT && *ins[q] < TG_FX_IN_IMAGE) *ins[q] += 1;
            }
            ops[k + 1] = o;
        }
        int nops = P->nops + 1;
        size_t len = sizeof(TgFx) + (size_t)nops * sizeof(TgFxOp) + (size_t)P->ntab * sizeof(float);
        out = (ImagePixels *)calloc(1, sizeof(ImagePixels));
        uint8_t *blob = out ? (uint8_t *)malloc(len) : NULL;
        if (blob) {
            TgFx f = { (uint32_t)sh, (uint32_t)nops, (uint32_t)P->ntab, 0 };
            memcpy(blob, &f, sizeof f);
            memcpy(blob + sizeof f, ops, (size_t)nops * sizeof(TgFxOp));
            if (P->ntab) memcpy(blob + sizeof f + (size_t)nops * sizeof(TgFxOp), P->tab, (size_t)P->ntab * sizeof(float));
            out->fx = blob;
            out->fx_len = len;
            out->fx_type = TG_IMAGE_FX;
            out->width = tw;
            out->height = th;
        } else { free(out); out = NULL; }
    }
    svg_filter_prog_free(P);
    free(P);
    return out;
}


/* (blob: URLs' bytes, registered by URL.createObjectURL) */
typedef struct { char *url; uint8_t *bytes; size_t n; } BlobBytes;
#define BLOB_SLOTS 1024
static BlobBytes g_blobs[BLOB_SLOTS];
static int g_nblobs, g_blob_next;
static pthread_mutex_t g_blob_mu = PTHREAD_MUTEX_INITIALIZER;
void image_cache_blob_register(const char *url, const uint8_t *bytes, size_t n)
{
    if (!url || !bytes) return;
    pthread_mutex_lock(&g_blob_mu);
    /* (full: the oldest goes) */
    BlobBytes *b = &g_blobs[g_nblobs < BLOB_SLOTS ? g_nblobs++ : (g_blob_next++ % BLOB_SLOTS)];
    free(b->url); free(b->bytes);
    b->url = strdup(url);
    b->bytes = (uint8_t *)malloc(n ? n : 1);
    if (b->bytes) memcpy(b->bytes, bytes, n);
    b->n = n;
    pthread_mutex_unlock(&g_blob_mu);
}
static bool blob_fetch(const char *url, uint8_t **out, size_t *n)
{
    bool ok = false;
    pthread_mutex_lock(&g_blob_mu);
    for (int i = 0; i < g_nblobs && !ok; i++)
        if (g_blobs[i].url && !strcmp(g_blobs[i].url, url) && g_blobs[i].bytes) {
            *out = (uint8_t *)malloc(g_blobs[i].n ? g_blobs[i].n : 1);
            if (*out) { memcpy(*out, g_blobs[i].bytes, g_blobs[i].n); *n = g_blobs[i].n; ok = true; }
        }
    pthread_mutex_unlock(&g_blob_mu);
    return ok;
}

/* (a blob: URL's bytes, for a frame to load: malloc'd) */
bool image_cache_blob_bytes(const char *url, uint8_t **out, size_t *n)
{
    return blob_fetch(url, out, n);
}

static bool fetch_entry(ImageEntry *e)
{
    const char *src = e->source;
    if (!strncmp(src, "cbfilter:", 9)) { const char *bar = strchr(src, '|'); if (bar) src = bar + 1; }
    if (!strncmp(src, "noexif:", 7)) src += 7;   /* (image-orientation: none: the same bytes, unturned) */
    if (!strncmp(src, "p3:", 3)) { src += 3; e->p3 = 1; }   /* (for a display-p3 canvas: the same bytes, decoded to P3) */
    if (url_is_data_url(src)) {
        e->bytes = data_url_decode(src, &e->nbytes);
        return e->bytes != NULL;
    }
    if (!strncmp(src, "blob:", 5)) return blob_fetch(src, &e->bytes, &e->nbytes);
    if (url_is_network_url(src)) return http_fetch(src, &e->bytes, &e->nbytes, e);
    return g_local_files && read_file(src, &e->bytes, &e->nbytes);
}

/* ------------------------------------------------------------------------- */
/* Worker pool                                                                */
/* ------------------------------------------------------------------------- */

static void enqueue_locked(ImageCache *c, ImageEntry *e)
{
    if (e->queued) return;
    e->queued = true;
    e->qnext = NULL;
    if (c->qtail) c->qtail->qnext = e; else c->qhead = e;
    c->qtail = e;
    c->busy++;
    pthread_cond_signal(&c->work);
}

static void notify_locked(ImageCache *c, ImageEntry *e)
{
    int st_ = atomic_load(&e->state);
    if ((st_ == ST_READY || st_ == ST_ERROR) && !e->loaded_once) {
        extern double page_load_trace_clock(void);
        double tr_ = page_load_trace_clock();
        if (tr_ > 0.0 && e->source && strncmp(e->source, "cyber-", 6))
            fprintf(stderr, "[load-trace] %.1f image in (%s): %.100s\n", tr_, st_ == ST_READY ? "ok" : "error", e->source);
        e->loaded_once = true;
    }
    e->notify_pending = true;
    pthread_cond_broadcast(&c->progress);
}

/* Fetch + sniff + decode one entry (called without the lock). */
static void work_entry(ImageCache *c, ImageEntry *e)
{
    int st = atomic_load(&e->state);
    if (st == ST_QUEUED) {
        atomic_store(&e->state, ST_FETCHING);
        bool ok = fetch_entry(e);
        int w = 0, h = 0;
        unsigned dims = 7;
        float ratio = 0.0f;
        if (ok) e->fmt = sniff(e->bytes, e->nbytes, &w, &h, &dims, &ratio);
        if (!ok || e->fmt == FMT_UNKNOWN) {
            /* Unknown magic: let stb try (TGA, PSD, ...). */
            if (ok) {
                int cw, ch, cc;
                if (stbi_info_from_memory(e->bytes, (int)e->nbytes, &cw, &ch, &cc)) {
                    w = cw; h = ch;
                } else {
                    ok = false;
                }
            }
        }
        if (!ok) {
            pthread_mutex_lock(&c->mu);
            { atomic_store(&e->state, ST_ERROR); atomic_fetch_add(&g_shape_gen, 1); }
            notify_locked(c, e);
            pthread_mutex_unlock(&c->mu);
            return;
        }
        /* (image-orientation: from-image: an EXIF orientation applied; 5-8 swap the sides) */
        e->orient = strncmp(e->source, "noexif:", 7) ? (unsigned char)image_orientation(e->bytes, e->nbytes, e->fmt) : 0;
        if (e->orient >= 5) { int t = w; w = h; h = t; }
        atomic_store(&e->nat_w, w);
        atomic_store(&e->nat_h, h);
        if (atomic_exchange(&e->asked_unsized, 0)) {
            g_size_generation++;
            if (getenv("CYBER_IMG_SIZE_LOG")) fprintf(stderr, "[img-size] %.120s %dx%d\n", e->source, w, h);
        }
        atomic_store(&e->dims, dims | 8u);   /* (8: known) */
        atomic_store(&e->ratio, dims & 4u && ratio > 0.0f ? ratio : h > 0 ? (float)w / (float)h : 0.0f);
        pthread_mutex_lock(&c->mu);
        atomic_store(&e->state, ST_SIZED);
        notify_locked(c, e);            /* layout can use the size now */
        pthread_mutex_unlock(&c->mu);
    }
    if (atomic_load(&e->state) == ST_ERROR) return;

    /* (an SVG with filters of its own: parsed into the DOM for them, which only the DOM's thread
     * may touch -- a worker's parse grew the node store under the page's script and style jobs,
     * Google Docs' heap corruption: handed to the main thread, image_cache_process_pending) */
    if (e->fmt == FMT_SVG && !e->fdoc && !dom_store_on_owner_thread() && svg_render_needs_dom((const char *)e->bytes, e->nbytes)) {
        pthread_mutex_lock(&c->mu);
        if (!e->main_decode) {
            if (c->nmq == c->capmq) {
                c->capmq = c->capmq ? c->capmq * 2 : 16;
                c->mq = (ImageEntry **)realloc(c->mq, (size_t)c->capmq * sizeof(*c->mq));
            }
            e->main_decode = true;
            c->mq[c->nmq++] = e;
        }
        notify_locked(c, e);   /* (wakes the main thread's wait) */
        pthread_mutex_unlock(&c->mu);
        return;
    }
    int ww = atomic_load(&e->want_w), wh = atomic_load(&e->want_h);
    int rw = ww, rh = wh;   /* (the request as taken) */
    if (e->fmt == FMT_SVG && !(atomic_load(&e->dims) & 4u) && ww >= (1 << 20) && atomic_load(&e->svg_w) > 0) {
        ww = atomic_load(&e->svg_w);
        wh = atomic_load(&e->svg_h);
    }
    int prev = atomic_exchange(&e->state, ST_DECODING);
    bool flt = !strncmp(e->source, "cbfilter:", 9);
    ImagePixels *px;
    {
        CP_SCOPE_CAT("image-decode", "img");
        px = decode_bytes(e, ww, wh);
        if (flt && px) {
            int tw, th;
            flt_target(e, &tw, &th);
            ImagePixels *q = pixels_filter_gpu(c, px, e->source, tw, th);
            if (q) { pixels_free(px); px = q; }
            /* (a list with a url() in it: no document here to find it in, the image as it is) */
        }
    }
    pthread_mutex_lock(&c->mu);
    if (!px) {
        if (!atomic_load(&e->pixels)) {
            LOG_ERROR("Failed to decode image %.120s", e->source);
            { atomic_store(&e->state, ST_ERROR); atomic_fetch_add(&g_shape_gen, 1); }
        } else {
            { atomic_store(&e->state, prev == ST_READY ? ST_READY : ST_ERROR); atomic_fetch_add(&g_shape_gen, 1); }
        }
    } else {
        px->gen = atomic_fetch_add(&g_pixels_gen, 1) + 1;
        ImagePixels *old = atomic_exchange(&e->pixels, px);
        if (!old || old->width != px->width || old->height != px->height) atomic_fetch_add(&g_shape_gen, 1);
        if (old) {
            if (c->nretired == c->capretired) {
                c->capretired = c->capretired ? c->capretired * 2 : 16;
                c->retired = (ImagePixels **)realloc(c->retired, (size_t)c->capretired * sizeof(*c->retired));
            }
            c->retired[c->nretired++] = old;
        }
        e->decoded_full = e->fmt != FMT_SVG && !flt &&
                          px->width >= atomic_load(&e->nat_w) && px->height >= atomic_load(&e->nat_h);
        atomic_store(&e->state, ST_READY);
        if (flt) {
            /* (painted at another size meanwhile: made again at that one) */
            int tw, th;
            flt_target(e, &tw, &th);
            if (tw != px->width || th != px->height) enqueue_locked(c, e);
        }
        /* A larger paint size requested while decoding: decode again
         * (only when the request grew, so a decoder that cannot reach the
         * target never loops). */
        if (!e->decoded_full && !flt &&
            (atomic_load(&e->want_w) > rw || atomic_load(&e->want_h) > rh)) {
            int tw, th;
            target_size(atomic_load(&e->nat_w), atomic_load(&e->nat_h),
                        atomic_load(&e->want_w), atomic_load(&e->want_h), &tw, &th);
            if (tw > px->width || th > px->height || e->fmt == FMT_SVG) enqueue_locked(c, e);
        }
        /* (a vector with no ratio, its paint size known since) */
        if (e->fmt == FMT_SVG && !(atomic_load(&e->dims) & 4u) && atomic_load(&e->want_w) >= (1 << 20) &&
            atomic_load(&e->svg_w) > 0 &&
            (atomic_load(&e->svg_w) != px->width || atomic_load(&e->svg_h) != px->height) &&
            (atomic_load(&e->svg_w) != ww || atomic_load(&e->svg_h) != wh))
            enqueue_locked(c, e);
    }
    notify_locked(c, e);
    pthread_mutex_unlock(&c->mu);
}

static void *worker_main(void *arg)
{
    ImageCache *c = (ImageCache *)arg;
    pthread_mutex_lock(&c->mu);
    for (;;) {
        while (!c->qhead && !c->stop) pthread_cond_wait(&c->work, &c->mu);
        if (c->stop) break;
        ImageEntry *e = c->qhead;
        c->qhead = e->qnext;
        if (!c->qhead) c->qtail = NULL;
        e->queued = false;
        e->working = true;
        pthread_mutex_unlock(&c->mu);
        work_entry(c, e);
        pthread_mutex_lock(&c->mu);
        e->working = false;
        c->busy--;
        pthread_cond_broadcast(&c->progress);
    }
    pthread_mutex_unlock(&c->mu);
    return NULL;
}

static void start_workers_locked(ImageCache *c)
{
    if (c->nthreads > 0) return;
    int n = 8;
    const char *v = cyber_getenv("CYBER_IMAGE_THREADS");
    if (v && *v) n = atoi(v);
    if (n < 1) n = 1;
    if (n > 32) n = 32;
    for (int i = 0; i < n; i++) {
        if (pthread_create(&c->threads[c->nthreads], NULL, worker_main, c) != 0) break;
        c->nthreads++;
    }
}

/* ------------------------------------------------------------------------- */
/* Entry table                                                                */
/* ------------------------------------------------------------------------- */

static ImageEntry *find_locked(ImageCache *c, const char *src, uint64_t h)
{
    if (!c->slots) return NULL;
    for (int i = (int)(h & (uint64_t)c->slot_mask);; i = (i + 1) & c->slot_mask) {
        int s = c->slots[i];
        if (!s) return NULL;
        ImageEntry *e = c->entries[s - 1];
        if (e->hash == h && strcmp(e->source, src) == 0) return e;
    }
}

static void rehash_locked(ImageCache *c, int nslots)
{
    free(c->slots);
    c->slots = (int *)calloc((size_t)nslots, sizeof(int));
    c->slot_mask = nslots - 1;
    for (int k = 0; k < c->count; k++) {
        int i = (int)(c->entries[k]->hash & (uint64_t)c->slot_mask);
        while (c->slots[i]) i = (i + 1) & c->slot_mask;
        c->slots[i] = k + 1;
    }
}

/* Find or create the entry for `src`; returns its handle (-1 on failure). */
static int get_entry_locked(ImageCache *c, const char *src, ImageEntry **out)
{
    uint64_t h = hash_str(src);
    ImageEntry *e = find_locked(c, src, h);
    if (e) {
        *out = e;
        for (int k = 0; k < c->count; k++) if (c->entries[k] == e) return k;
    }
    if (c->count == c->capacity) {
        int nc = c->capacity ? c->capacity * 2 : 64;
        ImageEntry **ne = (ImageEntry **)realloc(c->entries, (size_t)nc * sizeof(*ne));
        if (!ne) return -1;
        c->entries = ne;
        c->capacity = nc;
    }
    e = (ImageEntry *)calloc(1, sizeof(ImageEntry));
    if (!e) return -1;
    e->source = strdup(src);
    e->hash = h;
    atomic_store(&e->state, ST_QUEUED);
    int handle = c->count++;
    c->entries[handle] = e;
    if (!c->slots || c->count * 2 > c->slot_mask + 1) {
        int ns = c->slots ? (c->slot_mask + 1) * 2 : 256;
        while (c->count * 2 > ns) ns *= 2;
        rehash_locked(c, ns);
    } else {
        int i = (int)(h & (uint64_t)c->slot_mask);
        while (c->slots[i]) i = (i + 1) & c->slot_mask;
        c->slots[i] = handle + 1;
    }
    start_workers_locked(c);
    enqueue_locked(c, e);
    *out = e;
    return handle;
}

/* Record the paint size and re-decode when it exceeds the decoded size. */
static void want_size_locked(ImageCache *c, ImageEntry *e, int w, int h)
{
    if (!strncmp(e->source, "cbfilter:", 9)) {
        /* (a filter() image is made at the size it's painted at) */
        if (w <= 0 || h <= 0) return;
        int ow = atomic_load(&e->want_w), oh = atomic_load(&e->want_h);
        if (w <= ow && h <= oh) return;
        atomic_store(&e->want_w, w > ow ? w : ow);
        atomic_store(&e->want_h, h > oh ? h : oh);
        ImagePixels *px = atomic_load(&e->pixels);
        int tw, th;
        flt_target(e, &tw, &th);
        if (atomic_load(&e->state) == ST_READY && px && (tw != px->width || th != px->height)) enqueue_locked(c, e);
        return;
    }
    if (w <= 0 || h <= 0) {
        /* Natural size wanted. */
        w = 1 << 20;
        h = 1 << 20;
    } else if (w > atomic_load(&e->svg_w) || h > atomic_load(&e->svg_h)) {
        int sw = atomic_load(&e->svg_w), sh = atomic_load(&e->svg_h);
        atomic_store(&e->svg_w, w > sw ? w : sw);
        atomic_store(&e->svg_h, h > sh ? h : sh);
        /* (a vector with no ratio, decoded at its natural size: again at this one) */
        ImagePixels *spx = atomic_load(&e->pixels);
        if (atomic_load(&e->state) == ST_READY && spx && e->fmt == FMT_SVG && !(atomic_load(&e->dims) & 4u) &&
            atomic_load(&e->want_w) >= (1 << 20) &&
            (atomic_load(&e->svg_w) != spx->width || atomic_load(&e->svg_h) != spx->height))
            enqueue_locked(c, e);
    }
    int ow = atomic_load(&e->want_w), oh = atomic_load(&e->want_h);
    if (w <= ow && h <= oh) return;
    atomic_store(&e->want_w, w > ow ? w : ow);
    atomic_store(&e->want_h, h > oh ? h : oh);
    ImagePixels *px = atomic_load(&e->pixels);
    if (atomic_load(&e->state) == ST_READY && px && !e->decoded_full) {
        int tw, th;
        if (e->fmt == FMT_SVG) {
            tw = w < (1 << 20) ? w : 0;
            th = h < (1 << 20) ? h : 0;
        } else {
            target_size(atomic_load(&e->nat_w), atomic_load(&e->nat_h),
                        atomic_load(&e->want_w), atomic_load(&e->want_h), &tw, &th);
        }
        if (tw > px->width || th > px->height) enqueue_locked(c, e);
    }
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                 */
/* ------------------------------------------------------------------------- */

ImageCache *image_cache_create(void)
{
    ImageCache *c = (ImageCache *)calloc(1, sizeof(ImageCache));
    if (!c) return NULL;
    pthread_mutex_init(&c->mu, NULL);
    pthread_cond_init(&c->work, NULL);
    pthread_cond_init(&c->progress, NULL);
    return c;
}

void image_cache_destroy(ImageCache *c)
{
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    c->stop = true;
    pthread_cond_broadcast(&c->work);
    pthread_mutex_unlock(&c->mu);
    /* Workers finish the entry they are on (a fetch may take a while). */
    for (int i = 0; i < c->nthreads; i++) pthread_join(c->threads[i], NULL);
    for (int k = 0; k < c->count; k++) {
        ImageEntry *e = c->entries[k];
        pixels_free(atomic_load(&e->pixels));
        if (e->fdoc) html_document_free((HtmlDocument *)e->fdoc);
        free(e->bytes);
        free(e->acao);
        free(e->source);
        free(e);
    }
    for (int i = 0; i < c->nretired; i++) pixels_free(c->retired[i]);
    free(c->retired);
    free(c->mq);
    free(c->entries);
    free(c->slots);
    pthread_cond_destroy(&c->work);
    pthread_cond_destroy(&c->progress);
    pthread_mutex_destroy(&c->mu);
    free(c);
}

void image_cache_set_notify(ImageCache *c, ImageLoadCallback cb, void *user_data)
{
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    c->notify = cb;
    c->notify_ud = user_data;
    pthread_mutex_unlock(&c->mu);
}

int image_cache_request(ImageCache *c, const char *url_or_path, int want_w, int want_h)
{
    if (!c || !url_or_path || !url_or_path[0]) return -1;
    pthread_mutex_lock(&c->mu);
    ImageEntry *e = NULL;
    int handle = get_entry_locked(c, url_or_path, &e);
    if (handle >= 0) want_size_locked(c, e, want_w, want_h);
    pthread_mutex_unlock(&c->mu);
    return handle;
}

static bool natural_size_in(ImageCache *c, const char *url_or_path, int *out_w, int *out_h, bool layout);
bool image_cache_natural_size(ImageCache *c, const char *url_or_path, int *out_w, int *out_h)
{
    return natural_size_in(c, url_or_path, out_w, out_h, true);
}
/* (for painting alone, a background's or a border image's: its size come in moves no box, so no layout is
 * asked again for it (image_cache_size_generation); the pixels' coming repaints.  YouTube's storyboard
 * sheets, a layout each while scrubbing.  CYBER_IMG_PAINT_ASK=1: as a layout's) */
bool image_cache_natural_size_paint(ImageCache *c, const char *url_or_path, int *out_w, int *out_h)
{
    static int env = -1;
    if (env < 0) { const char *e = getenv("CYBER_IMG_PAINT_ASK"); env = e && e[0] == '1'; }
    return natural_size_in(c, url_or_path, out_w, out_h, env != 0);
}
static bool natural_size_in(ImageCache *c, const char *url_or_path, int *out_w, int *out_h, bool layout)
{
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (!c || !url_or_path || !url_or_path[0]) return false;
    pthread_mutex_lock(&c->mu);
    ImageEntry *e = NULL;
    int handle = get_entry_locked(c, url_or_path, &e);
    int w = 0, h = 0, st = ST_ERROR;
    if (handle >= 0) {
        w = atomic_load(&e->nat_w);
        h = atomic_load(&e->nat_h);
        st = atomic_load(&e->state);
        if (w <= 0 && layout) atomic_store(&e->asked_unsized, 1);
    }
    pthread_mutex_unlock(&c->mu);
    if (st == ST_ERROR || st == ST_QUEUED || st == ST_FETCHING) return false;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return w > 0 && h > 0;
}

bool image_cache_intrinsic(ImageCache *c, const char *url_or_path, unsigned *dims, float *ratio)
{
    *dims = 7;
    *ratio = 0.0f;
    if (!c || !url_or_path || !url_or_path[0]) return false;
    pthread_mutex_lock(&c->mu);
    ImageEntry *e = NULL;
    int handle = get_entry_locked(c, url_or_path, &e);
    int st = handle >= 0 ? atomic_load(&e->state) : ST_ERROR;
    if (handle >= 0) {
        unsigned d = atomic_load(&e->dims);
        int w = atomic_load(&e->nat_w), h = atomic_load(&e->nat_h);
        *dims = d & 8u ? d & 0x37u : 7u;
        *ratio = d & 8u ? atomic_load(&e->ratio) : h > 0 ? (float)w / (float)h : 0.0f;
    }
    pthread_mutex_unlock(&c->mu);
    return !(st == ST_ERROR || st == ST_QUEUED || st == ST_FETCHING);
}

int image_cache_anim_frames(ImageCache *c, const char *url_or_path, int *delays, int cap)
{
    /* (every image painted asks, each display list: a still one's answer kept too, by its url's hash.
     * The 32 places there were filled, and past them each build copied each image's bytes and
     * decoded a GIF whole again: 1.1 s of the Whole Foods page's main thread while scrolling) */
    enum { NT = 1024, ND = 64 };
    static struct { char *url; uint64_t h; int n; int d[ND]; } tab[NT];
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    if (!c || !url_or_path) return 0;
    char key[2200];
    uint64_t uh = hash_str(url_or_path);
    pthread_mutex_lock(&mu);
    int slot = (int)((uh * 11400714819323198485ull) >> 54);
    bool hit = tab[slot].url && tab[slot].h == uh && !strcmp(tab[slot].url, url_or_path);
    if (hit) {
        int n = tab[slot].n;
        bool have = true;
        /* (its frames gone from the cache since, another page's: decoded again) */
        if (n > 1) {
            snprintf(key, sizeof key, "cbgif1:%s", url_or_path);
            pthread_mutex_lock(&c->mu);
            ImageEntry *e = find_locked(c, key, hash_str(key));
            have = e && atomic_load(&e->state) >= ST_SIZED;
            pthread_mutex_unlock(&c->mu);
        }
        if (have) {
            for (int q = 0; q < n && q < cap && q < ND; q++) delays[q] = tab[slot].d[q];
            pthread_mutex_unlock(&mu);
            return n;
        }
    }
    int n = 0, d[ND] = { 0 };
    /* (the bytes copied: the entry may go while it decodes) */
    uint8_t *cb = NULL;
    size_t nb = 0;
    pthread_mutex_lock(&c->mu);
    ImageEntry *e = find_locked(c, url_or_path, uh);
    bool still = false;   /* (neither a GIF nor a WebP: one frame, no bytes copied to see it) */
    if (e && atomic_load(&e->state) >= ST_SIZED && e->bytes && e->nbytes > 0) {
        const uint8_t *b = e->bytes;
        bool gif = e->nbytes > 6 && !memcmp(b, "GIF8", 4);
        bool webp = e->nbytes > 16 && !memcmp(b, "RIFF", 4) && !memcmp(b + 8, "WEBP", 4);
        if (!gif && !webp) still = true;
        else if ((cb = (uint8_t *)malloc(e->nbytes)) != NULL) { memcpy(cb, e->bytes, e->nbytes); nb = e->nbytes; }
    }
    pthread_mutex_unlock(&c->mu);
    if (!cb && !still) { pthread_mutex_unlock(&mu); return 0; }
    n = 1;
    if (cb) {
    if (nb > 6 && !memcmp(cb, "GIF8", 4)) {
        int *dl = NULL, w = 0, h = 0, z = 0, comp = 0;
        stbi_uc *px = stbi_load_gif_from_memory(cb, (int)nb, &dl, &w, &h, &z, &comp, 4);
        if (px && z > 1 && w > 0 && h > 0) {
            n = z < ND ? z : ND;
            for (int k = 0; k < n; k++) {
                d[k] = dl ? dl[k] : 100;
                if (d[k] <= 10) d[k] = 100;   /* (browsers: a delay of 10 ms or less as 100) */
                if (k == 0) continue;
                snprintf(key, sizeof key, "cbgif%d:%s", k, url_or_path);
                image_cache_put_rgba(c, key, w, h, px + (size_t)k * (size_t)w * (size_t)h * 4);
            }
        }
        if (px) stbi_image_free(px);
        if (dl) STBI_FREE(dl);
    }
    /* (an animated WebP: its frames the same way, their durations from the timestamps) */
    if (nb > 16 && !memcmp(cb, "RIFF", 4) && !memcmp(cb + 8, "WEBP", 4)) {
        WebPBitstreamFeatures ft;
        if (WebPGetFeatures(cb, nb, &ft) == VP8_STATUS_OK && ft.has_animation) {
            uint8_t *fr[ND];
            int ts[ND], aw = 0, ah = 0, nf = 0;
            memset(fr, 0, sizeof fr);
            if (webp_anim_frames(cb, nb, &aw, &ah, fr, ts, ND, &nf) && nf > 1) {
                n = nf;
                for (int k = 0; k < nf; k++) {
                    d[k] = ts[k] - (k ? ts[k - 1] : 0);
                    if (d[k] <= 10) d[k] = 100;
                    if (k == 0) continue;
                    snprintf(key, sizeof key, "cbgif%d:%s", k, url_or_path);
                    image_cache_put_rgba(c, key, aw, ah, fr[k]);
                }
            }
            for (int k = 0; k < ND; k++) free(fr[k]);
        }
    }
    free(cb);
    }
    if (!hit) {
        free(tab[slot].url);
        tab[slot].url = strdup(url_or_path);
        tab[slot].h = uh;
    }
    if (tab[slot].url) { tab[slot].n = n; memcpy(tab[slot].d, d, sizeof d); }
    pthread_mutex_unlock(&mu);
    for (int q = 0; q < n && q < cap && q < ND; q++) delays[q] = d[q];
    return n;
}

bool image_cache_cors(ImageCache *c, const char *url_or_path, char *acao, size_t cap, bool *acac)
{
    if (!c || !url_or_path || !url_or_path[0]) return false;
    bool ok = false;
    pthread_mutex_lock(&c->mu);
    ImageEntry *e = find_locked(c, url_or_path, hash_str(url_or_path));
    if (e && atomic_load(&e->state) >= ST_SIZED) {
        ok = true;
        snprintf(acao, cap, "%s", e->acao ? e->acao : "");
        *acac = e->acac;
    }
    pthread_mutex_unlock(&c->mu);
    return ok;
}

bool image_cache_bytes(ImageCache *c, const char *url_or_path, const uint8_t **out, size_t *n)
{
    if (!c || !url_or_path || !url_or_path[0]) return false;
    bool ok = false;
    pthread_mutex_lock(&c->mu);
    ImageEntry *e = find_locked(c, url_or_path, hash_str(url_or_path));
    if (e && atomic_load(&e->state) >= ST_SIZED && e->bytes && e->nbytes > 0) { *out = e->bytes; *n = e->nbytes; ok = true; }
    pthread_mutex_unlock(&c->mu);
    return ok;
}

/* (whether the cache has an entry for it already: asking image_cache_status makes one, its fetch started) */
bool image_cache_known(ImageCache *c, const char *url_or_path)
{
    if (!c || !url_or_path || !url_or_path[0]) return false;
    pthread_mutex_lock(&c->mu);
    ImageEntry *e = find_locked(c, url_or_path, hash_str(url_or_path));
    pthread_mutex_unlock(&c->mu);
    return e != NULL;
}

int image_cache_status(ImageCache *c, const char *url_or_path)
{
    if (!c || !url_or_path || !url_or_path[0]) return -1;
    pthread_mutex_lock(&c->mu);
    ImageEntry *e = NULL;
    int handle = get_entry_locked(c, url_or_path, &e);
    int st = handle >= 0 ? atomic_load(&e->state) : ST_ERROR;
    pthread_mutex_unlock(&c->mu);
    if (st == ST_ERROR) return -1;
    return st >= ST_SIZED ? 1 : 0;
}

int image_cache_load_async(ImageCache *c, const char *url_or_path,
                           ImageLoadCallback callback, void *user_data)
{
    if (!c || !url_or_path || !url_or_path[0]) return -1;
    pthread_mutex_lock(&c->mu);
    ImageEntry *e = NULL;
    int handle = get_entry_locked(c, url_or_path, &e);
    if (handle >= 0) {
        want_size_locked(c, e, 0, 0);
        int st = atomic_load(&e->state);
        /* Already decoded: pixels were available before this call, so do not
         * notify again (re-notifying would re-trigger layout forever). */
        if (st != ST_READY && st != ST_ERROR) {
            e->callback = callback;
            e->user_data = user_data;
        }
    }
    pthread_mutex_unlock(&c->mu);
    return handle;
}

int image_cache_load(ImageCache *c, const char *url_or_path)
{
    int handle = image_cache_load_async(c, url_or_path, NULL, NULL);
    if (handle < 0) return -1;
    pthread_mutex_lock(&c->mu);
    ImageEntry *e = c->entries[handle];
    for (;;) {
        int st = atomic_load(&e->state);
        if (st == ST_ERROR) { handle = -1; break; }
        if (st == ST_READY && !e->queued) break;
        pthread_cond_wait(&c->progress, &c->mu);
    }
    pthread_mutex_unlock(&c->mu);
    return handle;
}

bool image_cache_process_pending(ImageCache *c)
{
    if (!c) return false;
    /* (SVGs with filters the workers handed over: decoded here, on the DOM's thread) */
    if (dom_store_on_owner_thread()) {
        pthread_mutex_lock(&c->mu);
        ImageEntry **mq = c->mq;
        int nmq = c->nmq;
        c->mq = NULL;
        c->nmq = c->capmq = 0;
        for (int i = 0; i < nmq; i++) mq[i]->main_decode = false;
        pthread_mutex_unlock(&c->mu);
        /* (only the parse of its filters here, ~5 ms for Google Docs' icon sheet; a worker draws it, ~20 ms that
         * sat in the frames between the document's parser scripts.  CYBER_SVG_MAIN_DRAW=1: drawn here too) */
        static int main_draw = -1;
        if (main_draw < 0) { const char *ev = getenv("CYBER_SVG_MAIN_DRAW"); main_draw = ev && ev[0] == '1'; }
        for (int i = 0; i < nmq; i++) {
            ImageEntry *e = mq[i];
            if (main_draw || c->nthreads <= 0) { work_entry(c, e); continue; }
            HtmlDocument *fd = html_parse((const char *)e->bytes, e->nbytes);
            if (!fd) { work_entry(c, e); continue; }
            pthread_mutex_lock(&c->mu);
            e->fdoc = fd;
            enqueue_locked(c, e);
            pthread_mutex_unlock(&c->mu);
        }
        free(mq);
    }
    /* Collect notifications under the lock, run callbacks outside it. */
    typedef struct { ImageLoadCallback cb; void *ud; char *url; } Note;
    Note *notes = NULL;
    int nn = 0, cap = 0;
    ImagePixels **retired = NULL;
    int nretired = 0;
    ImageLoadCallback global = NULL;
    void *global_ud = NULL;
    pthread_mutex_lock(&c->mu);
    for (int k = 0; k < c->count; k++) {
        ImageEntry *e = c->entries[k];
        if (!e->notify_pending) continue;
        e->notify_pending = false;
        int st = atomic_load(&e->state);
        if (nn == cap) {
            cap = cap ? cap * 2 : 32;
            notes = (Note *)realloc(notes, (size_t)cap * sizeof(Note));
        }
        notes[nn].cb = (st == ST_READY || st == ST_ERROR) ? e->callback : NULL;
        notes[nn].ud = e->user_data;
        notes[nn].url = strdup(e->source);
        nn++;
        if (st == ST_READY || st == ST_ERROR) e->callback = NULL;
    }
    retired = c->retired;
    nretired = c->nretired;
    c->retired = NULL;
    c->nretired = c->capretired = 0;
    global = c->notify;
    global_ud = c->notify_ud;
    pthread_mutex_unlock(&c->mu);

    /* Replaced pixel buffers: no paint is in progress on this thread. */
    for (int i = 0; i < nretired; i++) pixels_free(retired[i]);
    free(retired);

    for (int i = 0; i < nn; i++) {
        if (notes[i].cb) notes[i].cb(notes[i].url, notes[i].ud);
        if (global) global(notes[i].url, global_ud);
        free(notes[i].url);
    }
    free(notes);
    return nn > 0;
}

void image_cache_wait_pending(ImageCache *c)
{
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    while (c->busy > 0) pthread_cond_wait(&c->progress, &c->mu);
    pthread_mutex_unlock(&c->mu);
    image_cache_process_pending(c);
}

bool image_cache_wait_pending_ms(ImageCache *c, int timeout_ms)
{
    if (!c) return true;
    unsigned long long deadline = platform_get_time_ms() + (unsigned long long)(timeout_ms > 0 ? timeout_ms : 0);
    pthread_mutex_lock(&c->mu);
    while (c->busy > 0) {
        unsigned long long now = platform_get_time_ms();
        if (now >= deadline) break;
        cond_wait_ms(&c->progress, &c->mu, (int)(deadline - now));
    }
    bool done = c->busy == 0;
    pthread_mutex_unlock(&c->mu);
    image_cache_process_pending(c);
    return done;
}

bool image_cache_wait_progress(ImageCache *c, int timeout_ms)
{
    if (!c) return false;
    bool any = false;
    pthread_mutex_lock(&c->mu);
    for (int k = 0; k < c->count && !any; k++) any = c->entries[k]->notify_pending;
    if (!any && c->busy > 0) {
        cond_wait_ms(&c->progress, &c->mu, timeout_ms);
        for (int k = 0; k < c->count && !any; k++) any = c->entries[k]->notify_pending;
    }
    pthread_mutex_unlock(&c->mu);
    return any;
}

void image_cache_pending_counts(ImageCache *c, int *working, int *undelivered)
{
    *working = *undelivered = 0;
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    *working = c->busy;
    for (int k = 0; k < c->count; k++) *undelivered += c->entries[k]->notify_pending;
    pthread_mutex_unlock(&c->mu);
}

bool image_cache_has_work(ImageCache *c)
{
    if (!c) return false;
    pthread_mutex_lock(&c->mu);
    bool busy = c->busy > 0;
    pthread_mutex_unlock(&c->mu);
    return busy;
}

bool image_cache_has_pending(ImageCache *c)
{
    if (!c) return false;
    pthread_mutex_lock(&c->mu);
    bool pending = c->busy > 0;
    for (int k = 0; k < c->count && !pending; k++) pending = c->entries[k]->notify_pending;
    pthread_mutex_unlock(&c->mu);
    return pending;
}

/* What holds a document's load event (HTML: an img being fetched delays it, as do the
 * images its style asks for): an image not yet fetched and decoded once, or whose element
 * has not been told yet.  Not the engine's own paint images ("cyber-..." gradients, masks,
 * canvas and SVG tiles, which the frames painted while waiting make), nor an image decoded
 * again at another size: either kept YouTube's watch page from its load event while it kept
 * painting (~0.5 s past its last fetch). */
/* (the load-trace line of what still holds the load event when its wait gave up) */
void image_cache_log_pending_load(ImageCache *c)
{
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    for (int k = 0; k < c->count; k++) {
        ImageEntry *e = c->entries[k];
        if (e->source && !strncmp(e->source, "cyber-", 6)) continue;
        if (!((!e->loaded_once && (e->queued || e->working)) || (e->notify_pending && e->callback))) continue;
        fprintf(stderr, "[load-trace] image holding the load: queued %d working %d notify %d %.150s\n",
                e->queued, e->working, e->notify_pending, e->source ? e->source : "?");
    }
    pthread_mutex_unlock(&c->mu);
}

bool image_cache_has_pending_load(ImageCache *c)
{
    if (!c) return false;
    pthread_mutex_lock(&c->mu);
    bool pending = false;
    for (int k = 0; k < c->count && !pending; k++) {
        ImageEntry *e = c->entries[k];
        if (e->source && !strncmp(e->source, "cyber-", 6)) continue;
        pending = (!e->loaded_once && (e->queued || e->working)) || (e->notify_pending && e->callback);
    }
    pthread_mutex_unlock(&c->mu);
    return pending;
}

bool image_cache_get(ImageCache *c, int handle,
                     int *out_width, int *out_height, int *out_channels,
                     uint8_t **out_pixels)
{
    if (!c || handle < 0) return false;
    pthread_mutex_lock(&c->mu);
    ImageEntry *e = handle < c->count ? c->entries[handle] : NULL;
    pthread_mutex_unlock(&c->mu);
    if (!e) return false;
    ImagePixels *px = atomic_load(&e->pixels);
    if (!px || !px_cpu(px, handle)) return false;   /* (none here for one the GPU draws, an SVG's drawn here when asked for) */
    if (out_width)    *out_width    = px->width;
    if (out_height)   *out_height   = px->height;
    if (out_channels) *out_channels = 4;
    if (out_pixels)   *out_pixels   = px->data;
    return true;
}

/* Whether handle's image is a vector one (SVG): rasterized for its size, its texels drawn whole. */
bool image_cache_is_vector(ImageCache *c, int handle)
{
    if (!c || handle < 0) return false;
    pthread_mutex_lock(&c->mu);
    ImageEntry *e = handle < c->count ? c->entries[handle] : NULL;
    pthread_mutex_unlock(&c->mu);
    return e && atomic_load(&e->pixels) && e->fmt == FMT_SVG;
}

uint64_t image_cache_shape_generation(void) { return atomic_load(&g_shape_gen); }

uint64_t image_cache_generation(ImageCache *c, int handle)
{
    if (!c || handle < 0) return 0;
    pthread_mutex_lock(&c->mu);
    ImageEntry *e = handle < c->count ? c->entries[handle] : NULL;
    pthread_mutex_unlock(&c->mu);
    ImagePixels *px = e ? atomic_load(&e->pixels) : NULL;
    return px ? px->gen : 0;
}

bool image_cache_get_natural(ImageCache *c, int handle, int *out_w, int *out_h)
{
    if (!c || handle < 0) return false;
    pthread_mutex_lock(&c->mu);
    ImageEntry *e = handle < c->count ? c->entries[handle] : NULL;
    pthread_mutex_unlock(&c->mu);
    if (!e) return false;
    int w = atomic_load(&e->nat_w), h = atomic_load(&e->nat_h);
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return w > 0 && h > 0;
}

void image_cache_stats(ImageCache *c, ImageCacheStats *s)
{
    memset(s, 0, sizeof(*s));
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    s->entries = c->count;
    for (int k = 0; k < c->count; k++) {
        ImageEntry *e = c->entries[k];
        int st = atomic_load(&e->state);
        if (st == ST_READY) s->ready++;
        else if (st == ST_ERROR) s->errors++;
        else s->pending++;
        ImagePixels *px = atomic_load(&e->pixels);
        if (px) s->pixel_bytes += (size_t)px->width * (size_t)px->height * 4;
        s->compressed_bytes += e->nbytes;
    }
    pthread_mutex_unlock(&c->mu);
}

/* Insert or replace an image whose pixels the caller already has (decoded
 * video frames).  The entry is never fetched; replaced pixels retire like a
 * re-decode's, so a pointer from image_cache_get stays valid until the next
 * image_cache_process_pending(). */
static int put_pixels(ImageCache *c, const char *key, int w, int h, ImagePixels *px);
int image_cache_put_rgba(ImageCache *c, const char *key, int w, int h, const uint8_t *rgba)
{
    if (!c || !key || !key[0] || w <= 0 || h <= 0 || !rgba) return -1;
    ImagePixels *px = (ImagePixels *)calloc(1, sizeof(*px));
    if (!px) return -1;
    size_t n_ = (size_t)w * (size_t)h * 4;
    px->big = n_ >= BIG_MIN;
    px->data = px->big ? big_take(n_) : NULL;
    if (!px->data) px->data = (uint8_t *)malloc(n_);
    if (!px->data) { free(px); return -1; }
    memcpy(px->data, rgba, n_);
    px->width = w;
    px->height = h;
    px->opaque = !strncmp(key, "cyber-video-frame:", 18);
    return put_pixels(c, key, w, h, px);
}

bool image_cache_opaque(ImageCache *c, int handle)
{
    if (!c || handle < 0) return false;
    pthread_mutex_lock(&c->mu);
    ImageEntry *e = handle < c->count ? c->entries[handle] : NULL;
    pthread_mutex_unlock(&c->mu);
    if (!e) return false;
    ImagePixels *px = atomic_load(&e->pixels);
    return px && px->opaque;
}

int image_cache_put_dl(ImageCache *c, const char *key, int w, int h, const DisplayList *src)
{
    if (!c || !key || !key[0] || w <= 0 || h <= 0 || !src) return -1;
    ImagePixels *px = (ImagePixels *)calloc(1, sizeof(*px));
    DisplayList *dl = (DisplayList *)calloc(1, sizeof(*dl));
    if (!px || !dl) { free(px); free(dl); return -1; }
    dl->cmds = (DisplayListCmd *)malloc(((size_t)src->count + 1) * sizeof(DisplayListCmd));
    dl->masks = (DisplayMask *)malloc(((size_t)src->mask_count + 1) * sizeof(DisplayMask));
    if (!dl->cmds || !dl->masks) { free(dl->cmds); free(dl->masks); free(dl); free(px); return -1; }
    if (src->count) memcpy(dl->cmds, src->cmds, (size_t)src->count * sizeof(DisplayListCmd));
    if (src->mask_count) memcpy(dl->masks, src->masks, (size_t)src->mask_count * sizeof(DisplayMask));
    dl->count = dl->capacity = src->count;
    dl->mask_count = dl->mask_capacity = src->mask_count;
    px->dl = dl;
    px->width = w;
    px->height = h;
    return put_pixels(c, key, w, h, px);
}

int image_cache_put_fx(ImageCache *c, const char *key, int w, int h, const void *fx, size_t len)
{
    if (!c || !key || !key[0] || w <= 0 || h <= 0 || !fx || !len) return -1;
    ImagePixels *px = (ImagePixels *)calloc(1, sizeof(*px));
    if (!px) return -1;
    px->fx = (uint8_t *)malloc(len);
    if (!px->fx) { free(px); return -1; }
    memcpy(px->fx, fx, len);
    px->fx_len = len;
    px->fx_type = TG_IMAGE_FX;
    px->width = w;
    px->height = h;
    return put_pixels(c, key, w, h, px);
}

int image_cache_put_vec(ImageCache *c, const char *key, int w, int h, const void *vec, size_t len)
{
    if (!c || !key || !key[0] || w <= 0 || h <= 0 || !vec || !len) return -1;
    ImagePixels *px = (ImagePixels *)calloc(1, sizeof(*px));
    if (!px) return -1;
    px->fx = (uint8_t *)malloc(len);
    if (!px->fx) { free(px); return -1; }
    memcpy(px->fx, vec, len);
    px->fx_len = len;
    px->fx_type = TG_IMAGE_VEC;
    px->width = w;
    px->height = h;
    return put_pixels(c, key, w, h, px);
}

int image_cache_put_canvas(ImageCache *c, const char *key, int w, int h)
{
    if (!c || !key || !key[0] || w <= 0 || h <= 0) return -1;
    ImagePixels *px = (ImagePixels *)calloc(1, sizeof(*px));
    if (!px) return -1;
    px->canvas = true;
    px->width = w;
    px->height = h;
    return put_pixels(c, key, w, h, px);
}

int image_cache_put_gpu(ImageCache *c, const char *key, int w, int h)
{
    if (!c || !key || !key[0] || w <= 0 || h <= 0) return -1;
    ImagePixels *px = (ImagePixels *)calloc(1, sizeof(*px));
    if (!px) return -1;
    px->gpu_only = true;
    px->width = w;
    px->height = h;
    px->opaque = !strncmp(key, "cyber-video-frame:", 18);
    return put_pixels(c, key, w, h, px);
}

bool image_cache_gpu_only(ImageCache *c, const char *key)
{
    if (!c || !key || !key[0]) return false;
    pthread_mutex_lock(&c->mu);
    ImageEntry *e = find_locked(c, key, hash_str(key));
    ImagePixels *px = e ? atomic_load(&e->pixels) : NULL;
    bool r = px && px->gpu_only;
    pthread_mutex_unlock(&c->mu);
    return r;
}

bool image_cache_read_now(int handle, int *w, int *h, uint8_t **rgba)
{
    *rgba = NULL;
    if (!g_reader || !pthread_equal(pthread_self(), g_reader_thread)) return false;
    return g_reader(handle, w, h, rgba);
}

bool image_cache_ready(ImageCache *c, int handle, int *w, int *h)
{
    if (!c || handle < 0) return false;
    pthread_mutex_lock(&c->mu);
    ImageEntry *e = handle < c->count ? c->entries[handle] : NULL;
    pthread_mutex_unlock(&c->mu);
    ImagePixels *px = e ? atomic_load(&e->pixels) : NULL;
    if (!px || (!px->data && !px->dl && !px->fx && !px->canvas && !px->gpu_only)) return false;
    if (w) *w = px->width;
    if (h) *h = px->height;
    return true;
}

bool image_cache_get_fx(ImageCache *c, int handle, int *w, int *h, const uint8_t **fx, size_t *len, int *type)
{
    if (!c || handle < 0) return false;
    pthread_mutex_lock(&c->mu);
    ImageEntry *e = handle < c->count ? c->entries[handle] : NULL;
    pthread_mutex_unlock(&c->mu);
    ImagePixels *px = e ? atomic_load(&e->pixels) : NULL;
    if (!px || !px->fx) return false;
    if (w) *w = px->width;
    if (h) *h = px->height;
    if (fx) *fx = px->fx;
    if (len) *len = px->fx_len;
    if (type) *type = px->fx_type;
    return true;
}

bool image_cache_get_dl(ImageCache *c, int handle, int *w, int *h, const DisplayList **dl)
{
    if (!c || handle < 0) return false;
    pthread_mutex_lock(&c->mu);
    ImageEntry *e = handle < c->count ? c->entries[handle] : NULL;
    pthread_mutex_unlock(&c->mu);
    ImagePixels *px = e ? atomic_load(&e->pixels) : NULL;
    if (!px || !px->dl) return false;
    if (w) *w = px->width;
    if (h) *h = px->height;
    if (dl) *dl = px->dl;
    return true;
}

/* (key's entry, new or replaced, with pixels px published) */
static int put_pixels(ImageCache *c, const char *key, int w, int h, ImagePixels *px)
{
    pthread_mutex_lock(&c->mu);
    uint64_t hs = hash_str(key);
    ImageEntry *e = find_locked(c, key, hs);
    int handle = -1;
    if (e) {
        for (int k = 0; k < c->count; k++) if (c->entries[k] == e) { handle = k; break; }
    } else {
        if (c->count == c->capacity) {
            int nc = c->capacity ? c->capacity * 2 : 64;
            ImageEntry **ne = (ImageEntry **)realloc(c->entries, (size_t)nc * sizeof(*ne));
            if (!ne) { pthread_mutex_unlock(&c->mu); pixels_free(px); return -1; }
            c->entries = ne;
            c->capacity = nc;
        }
        e = (ImageEntry *)calloc(1, sizeof(ImageEntry));
        if (!e) { pthread_mutex_unlock(&c->mu); pixels_free(px); return -1; }
        e->source = strdup(key);
        e->hash = hs;
        handle = c->count++;
        c->entries[handle] = e;
        if (!c->slots || c->count * 2 > c->slot_mask + 1) {
            int ns = c->slots ? (c->slot_mask + 1) * 2 : 256;
            while (c->count * 2 > ns) ns *= 2;
            rehash_locked(c, ns);
        } else {
            int i = (int)(hs & (uint64_t)c->slot_mask);
            while (c->slots[i]) i = (i + 1) & c->slot_mask;
            c->slots[i] = handle + 1;
        }
    }
    e->decoded_full = 1;
    atomic_store(&e->nat_w, w);
    atomic_store(&e->nat_h, h);
    px->gen = atomic_fetch_add(&g_pixels_gen, 1) + 1;
    ImagePixels *old = atomic_exchange(&e->pixels, px);
    if (!old || old->width != px->width || old->height != px->height) atomic_fetch_add(&g_shape_gen, 1);
    atomic_store(&e->state, ST_READY);
    e->loaded_once = true;
    if (old) {
        if (c->nretired == c->capretired) {
            c->capretired = c->capretired ? c->capretired * 2 : 16;
            c->retired = (ImagePixels **)realloc(c->retired, (size_t)c->capretired * sizeof(*c->retired));
        }
        c->retired[c->nretired++] = old;
    }
    pthread_mutex_unlock(&c->mu);
    return handle;
}

/* (a new load of an image whose last fetch failed: fetched again, as an img element's "update the image data" finds
 * no available image for a failed response) */
void image_cache_retry_failed(ImageCache *c, const char *url_or_path)
{
    if (!c || !url_or_path || !url_or_path[0]) return;
    pthread_mutex_lock(&c->mu);
    ImageEntry *e = find_locked(c, url_or_path, hash_str(url_or_path));
    if (e && atomic_load(&e->state) == ST_ERROR && strncmp(url_or_path, "data:", 5) && strncmp(url_or_path, "cbfilter:", 9)) {
        atomic_store(&e->state, ST_QUEUED);
        enqueue_locked(c, e);
    }
    pthread_mutex_unlock(&c->mu);
}
