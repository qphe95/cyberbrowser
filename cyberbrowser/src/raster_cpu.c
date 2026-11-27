/*
 * raster_cpu.c - the CPU rasterizer (raster_cpu.h): paints a display list
 * into an RGB buffer, with the glyph atlases and images a RasterResources
 * gives.  No page engine: the GPU process links it too (raster_page.c has the
 * page engine's side).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

#include "raster_cpu.h"
#include "display_list.h"
#include "glyph_atlas.h"

typedef struct {
    uint8_t r, g, b;
} RGB;
_Static_assert(sizeof(RGB) == 3, "raster_display_list's buffer is packed RGB");

static inline void set_pixel(RGB *pixels, int width, int height, int x, int y, RGB c) {
    if (x < 0 || y < 0 || x >= width || y >= height) return;
    pixels[y * width + x] = c;
}

static inline RGB blend_over(RGB dst, float sr, float sg, float sb, float sa) {
    if (sa <= 0.0f) return dst;
    if (sa >= 1.0f) {
        RGB r = { (uint8_t)(sr * 255.0f + 0.5f),
                  (uint8_t)(sg * 255.0f + 0.5f),
                  (uint8_t)(sb * 255.0f + 0.5f) };
        return r;
    }
    RGB out;
    out.r = (uint8_t)(dst.r * (1.0f - sa) + sr * 255.0f * sa + 0.5f);
    out.g = (uint8_t)(dst.g * (1.0f - sa) + sg * 255.0f * sa + 0.5f);
    out.b = (uint8_t)(dst.b * (1.0f - sa) + sb * 255.0f * sa + 0.5f);
    return out;
}

static void fill_rect(RGB *pixels, int width, int height,
                      int x0, int y0, int x1, int y1,
                      float r, float g, float b, float a) {
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= width) x1 = width - 1;
    if (y1 >= height) y1 = height - 1;
    for (int y = y0; y <= y1; y++) {
        RGB *row = &pixels[y * width];
        for (int x = x0; x <= x1; x++) {
            row[x] = blend_over(row[x], r, g, b, a);
        }
    }
}

static void draw_hline(RGB *pixels, int width, int height,
                       int x0, int x1, int y,
                       float r, float g, float b, float a) {
    if (y < 0 || y >= height) return;
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
    if (x0 < 0) x0 = 0;
    if (x1 >= width) x1 = width - 1;
    RGB *row = &pixels[y * width];
    for (int x = x0; x <= x1; x++) {
        row[x] = blend_over(row[x], r, g, b, a);
    }
}

static void draw_vline(RGB *pixels, int width, int height,
                       int x, int y0, int y1,
                       float r, float g, float b, float a) {
    if (x < 0 || x >= width) return;
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
    if (y0 < 0) y0 = 0;
    if (y1 >= height) y1 = height - 1;
    for (int y = y0; y <= y1; y++) {
        RGB *p = &pixels[y * width + x];
        *p = blend_over(*p, r, g, b, a);
    }
}

static void draw_rect_outline(RGB *pixels, int width, int height,
                              int x0, int y0, int x1, int y1,
                              float r, float g, float b, float a) {
    draw_hline(pixels, width, height, x0, x1, y0, r, g, b, a);
    draw_hline(pixels, width, height, x0, x1, y1, r, g, b, a);
    draw_vline(pixels, width, height, x0, y0, y1, r, g, b, a);
    draw_vline(pixels, width, height, x1, y0, y1, r, g, b, a);
}

static void draw_glyph(RGB *pixels, int img_width, int img_height,
                       const uint8_t *atlas, int atlas_w, int atlas_h,
                       const DisplayListCmd *cmd)
{
    /* Resample the atlas region into the destination rect (cmd->x/y/w/h) so
     * glyphs render at the scaled font size, not the 16px atlas size.
     * Sampling at pixel centers keeps the nearest-neighbor lookup stable,
     * and sampling in the glyph's own texels (its corner plus an offset, not
     * a texture coordinate) makes that lookup the same wherever in the atlas
     * the glyph is. */
    if (cmd->w <= 0.0f || cmd->h <= 0.0f) return;
    int rx = (int)lroundf(cmd->u.glyph.u0 * (float)atlas_w);
    int ry = (int)lroundf(cmd->u.glyph.v0 * (float)atlas_h);
    float rw = (cmd->u.glyph.u1 - cmd->u.glyph.u0) * (float)atlas_w;
    float rh = (cmd->u.glyph.v1 - cmd->u.glyph.v0) * (float)atlas_h;
    int dx0 = (int)floorf(cmd->x);
    int dy0 = (int)floorf(cmd->y);
    int dx1 = (int)ceilf(cmd->x + cmd->w);
    int dy1 = (int)ceilf(cmd->y + cmd->h);
    if (dx0 < 0) dx0 = 0;
    if (dy0 < 0) dy0 = 0;
    if (dx1 > img_width) dx1 = img_width;
    if (dy1 > img_height) dy1 = img_height;
    if (dx0 >= dx1 || dy0 >= dy1) return;

    for (int dy = dy0; dy < dy1; dy++) {
        float v = (dy + 0.5f - cmd->y) / cmd->h;
        int sy = ry + (int)floorf(v * rh);
        if (sy < 0) sy = 0;
        if (sy >= atlas_h) sy = atlas_h - 1;
        for (int dx = dx0; dx < dx1; dx++) {
            float u = (dx + 0.5f - cmd->x) / cmd->w;
            int sx = rx + (int)floorf(u * rw);
            if (sx < 0) sx = 0;
            if (sx >= atlas_w) sx = atlas_w - 1;
            uint8_t a8 = atlas[sy * atlas_w + sx];
            if (a8 == 0) continue;
            float alpha = (a8 / 255.0f) * cmd->a;
            pixels[dy * img_width + dx] = blend_over(pixels[dy * img_width + dx],
                                                      cmd->r, cmd->g, cmd->b, alpha);
        }
    }
}

/* An image's texel at (tx, ty), clamped to its part [lo, hi] and premultiplied. */
static void image_texel(const uint8_t *src, int sw, int lx, int ly, int hx, int hy, int tx, int ty, float out[4])
{
    if (tx < lx) tx = lx;
    if (tx > hx) tx = hx;
    if (ty < ly) ty = ly;
    if (ty > hy) ty = hy;
    const uint8_t *p = src + ((size_t)ty * sw + tx) * 4;
    float a = p[3] / 255.0f;
    out[0] = p[0] / 255.0f * a;
    out[1] = p[1] / 255.0f * a;
    out[2] = p[2] / 255.0f * a;
    out[3] = a;
}

/* Bilinear at (tx, ty) in texels, within the part lim (u0 v0 u1 v1 in texels). */
static void image_bilinear(const uint8_t *src, int sw, int sh, const float lim[4], float tx, float ty, float out[4])
{
    float x0 = lim[0] + 0.5f, x1 = lim[2] - 0.5f, y0 = lim[1] + 0.5f, y1 = lim[3] - 0.5f;
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;
    tx = tx < x0 ? x0 : tx > x1 ? x1 : tx;
    ty = ty < y0 ? y0 : ty > y1 ? y1 : ty;
    int lx = (int)floorf(lim[0]), ly = (int)floorf(lim[1]), hx = (int)ceilf(lim[2]) - 1, hy = (int)ceilf(lim[3]) - 1;
    if (lx < 0) lx = 0;
    if (ly < 0) ly = 0;
    if (hx > sw - 1) hx = sw - 1;
    if (hy > sh - 1) hy = sh - 1;
    if (hx < lx) hx = lx;
    if (hy < ly) hy = ly;
    float fx = tx - 0.5f, fy = ty - 0.5f;
    int ix = (int)floorf(fx), iy = (int)floorf(fy);
    float wx = fx - ix, wy = fy - iy;
    float a[4], b[4], c[4], d[4];
    image_texel(src, sw, lx, ly, hx, hy, ix, iy, a);
    image_texel(src, sw, lx, ly, hx, hy, ix + 1, iy, b);
    image_texel(src, sw, lx, ly, hx, hy, ix, iy + 1, c);
    image_texel(src, sw, lx, ly, hx, hy, ix + 1, iy + 1, d);
    for (int k = 0; k < 4; k++) {
        float top = a[k] + (b[k] - a[k]) * wx, bot = c[k] + (d[k] - c[k]) * wx;
        out[k] = top + (bot - top) * wy;
    }
}

static void draw_image(RGB *pixels, int img_width, int img_height,
                       const RasterResources *res, const DisplayListCmd *cmd)
{
    int src_w = 0, src_h = 0, src_ch = 0;
    const uint8_t *src = NULL;
    if (!res->image || !res->image(res->user, cmd->u.image.image_handle, &src, &src_w, &src_h, &src_ch))
        return;
    if (!src || src_w <= 0 || src_h <= 0 || src_ch != 4) return;

    int dx0 = (int)floorf(cmd->x);
    int dy0 = (int)floorf(cmd->y);
    int dx1 = (int)floorf(cmd->x + cmd->w);
    int dy1 = (int)floorf(cmd->y + cmd->h);
    if (dx0 < 0) dx0 = 0;
    if (dy0 < 0) dy0 = 0;
    if (dx1 > img_width) dx1 = img_width;
    if (dy1 > img_height) dy1 = img_height;
    if (dx0 >= dx1 || dy0 >= dy1) return;

    /* (scaled, and not pixelated: smoothly, as the GPU process draws it, gpu.frag's image_smooth) */
    /* (the whole image, as below: this rasterizer draws no part of one) */
    float lim[4] = { 0.0f, 0.0f, (float)src_w, (float)src_h };
    float kx = cmd->w > 0.0f ? src_w / cmd->w : 1.0f, ky = cmd->h > 0.0f ? src_h / cmd->h : 1.0f;
    if (cmd->r < 0.5f && (fabsf(kx - 1.0f) >= 1e-3f || fabsf(ky - 1.0f) >= 1e-3f)) {
        int ix0 = (int)floorf(cmd->x), iy0 = (int)floorf(cmd->y);
        int nx = (int)ceilf(kx - 1e-3f), ny = (int)ceilf(ky - 1e-3f);
        nx = nx < 1 ? 1 : nx > 8 ? 8 : nx;
        ny = ny < 1 ? 1 : ny > 8 ? 8 : ny;
        for (int dy = dy0; dy < dy1; dy++) {
            for (int dx = dx0; dx < dx1; dx++) {
                float f0x = lim[0] + (float)(dx - ix0) * kx, f0y = lim[1] + (float)(dy - iy0) * ky;
                float sum[4] = { 0, 0, 0, 0 }, s[4];
                for (int j = 0; j < ny; j++)
                    for (int i = 0; i < nx; i++) {
                        image_bilinear(src, src_w, src_h, lim, f0x + (i + 0.5f) / nx * kx, f0y + (j + 0.5f) / ny * ky, s);
                        for (int k = 0; k < 4; k++) sum[k] += s[k];
                    }
                float n = (float)(nx * ny), a = sum[3] / n;
                if (a <= 0.0f) continue;
                pixels[dy * img_width + dx] = blend_over(pixels[dy * img_width + dx], sum[0] / n / a, sum[1] / n / a, sum[2] / n / a, a);
            }
        }
        return;
    }

    for (int dy = dy0; dy < dy1; dy++) {
        float v = (cmd->h > 0.0f) ? ((float)(dy - dy0) / cmd->h) : 0.0f;
        int sy = (int)floorf(v * (float)src_h);
        if (sy < 0) sy = 0;
        if (sy >= src_h) sy = src_h - 1;
        for (int dx = dx0; dx < dx1; dx++) {
            float u = (cmd->w > 0.0f) ? ((float)(dx - dx0) / cmd->w) : 0.0f;
            int sx = (int)floorf(u * (float)src_w);
            if (sx < 0) sx = 0;
            if (sx >= src_w) sx = src_w - 1;
            int si = (sy * src_w + sx) * 4;
            uint8_t a = src[si + 3];
            if (a == 0) continue;
            pixels[dy * img_width + dx] = blend_over(pixels[dy * img_width + dx],
                                                     src[si] / 255.0f,
                                                     src[si + 1] / 255.0f,
                                                     src[si + 2] / 255.0f,
                                                     a / 255.0f);
        }
    }
}

/* Coverage of a rounded rectangle at (px, py): inside unless in a corner's
 * quadrant and outside its ellipse (about one pixel of anti-aliasing). */
static float rrect_alpha(float x, float y, float w, float h, const float *rx, const float *ry,
                         float px, float py)
{
    float lx = px - x, ly = py - y;
    if (w <= 0.0f || h <= 0.0f || lx < 0.0f || ly < 0.0f || lx > w || ly > h) return 0.0f;
    int c = -1;
    float cx = 0, cy = 0;
    if (lx < rx[0] && ly < ry[0]) { c = 0; cx = rx[0]; cy = ry[0]; }
    else if (lx > w - rx[1] && ly < ry[1]) { c = 1; cx = w - rx[1]; cy = ry[1]; }
    else if (lx > w - rx[2] && ly > h - ry[2]) { c = 2; cx = w - rx[2]; cy = h - ry[2]; }
    else if (lx < rx[3] && ly > h - ry[3]) { c = 3; cx = rx[3]; cy = h - ry[3]; }
    if (c < 0 || rx[c] <= 0.0f || ry[c] <= 0.0f) return 1.0f;
    float nx = (lx - cx) / rx[c], ny = (ly - cy) / ry[c];
    float d = sqrtf(nx * nx + ny * ny);
    float r = rx[c] < ry[c] ? rx[c] : ry[c];
    float a = 0.5f - (d - 1.0f) * r;
    return a < 0.0f ? 0.0f : a > 1.0f ? 1.0f : a;
}

/* (corner-shape: the distance in from a corner's curve, superellipse(K), at
 * u, v in from its two edges; gu, gv its normal) */
static float corner_din(float u, float v, float rx, float ry, float K, float *gu, float *gv)
{
    bool cv = K < 0.0f;
    float n = exp2f(fabsf(K));
    float p = cv ? u / rx : 1.0f - u / rx, q = cv ? v / ry : 1.0f - v / ry;
    /* (a bevel's line goes on past its ends; a curve's ends meet the sides square) */
    if (n == 1.0f) {
        float g1 = 1.0f / rx, g2 = 1.0f / ry, gl = sqrtf(g1 * g1 + g2 * g2);
        *gu = g1 / gl; *gv = g2 / gl;
        return (1.0f - p - q) / gl;
    }
    if (p < 0.0f) p = 0.0f;
    if (q < 0.0f) q = 0.0f;
    float m = fmaxf(p, q), norm, dp, dq;
    if (m <= 0.0f) { *gu = *gv = 0.7071f; return cv ? -fminf(rx, ry) : fminf(rx, ry); }
    if (n > 60.0f) { norm = m; dp = p >= q ? 1.0f : 0.0f; dq = 1.0f - dp; }
    else if (n == 1.0f) { norm = p + q; dp = dq = 1.0f; }
    else {
        norm = m * powf(powf(p / m, n) + powf(q / m, n), 1.0f / n);
        dp = powf(p / norm, n - 1.0f); dq = powf(q / norm, n - 1.0f);
    }
    float g1 = dp / rx, g2 = dq / ry, gl = sqrtf(g1 * g1 + g2 * g2);
    if (gl <= 1e-6f) gl = 1e-6f;
    *gu = g1 / gl; *gv = g2 / gl;
    return (cv ? norm - 1.0f : 1.0f - norm) / gl;
}

/* (a rounded box with corner shapes, K per corner from stop_pos[4..7]: covered
 * inside its contour moved in by ins (t r b l), sharp edges but round corners') */
static float shaped_alpha(float x, float y, float w, float h, const float *rx, const float *ry, const float *K,
                          const float *ins, float px, float py)
{
    float lx = px - x, ly = py - y;
    if (w <= 0.0f || h <= 0.0f || lx < ins[3] || ly < ins[0] || lx > w - ins[1] || ly > h - ins[2]) return 0.0f;
    int c = lx < w * 0.5f ? (ly < h * 0.5f ? 0 : 3) : (ly < h * 0.5f ? 1 : 2);
    float u = (c == 0 || c == 3) ? lx : w - lx, v = c < 2 ? ly : h - ly;
    float iu = (c == 0 || c == 3) ? ins[3] : ins[1], iv = c < 2 ? ins[0] : ins[2];
    if (rx[c] <= 0.0f || ry[c] <= 0.0f || K[c] >= 15.0f) return 1.0f;
    float gu, gv, d = corner_din(u, v, rx[c], ry[c], K[c], &gu, &gv);
    if (gu + gv > 0.0f) d -= (gu * iu + gv * iv) / (gu + gv);
    return d < -0.5f ? 0.0f : d > 0.5f ? 1.0f : d + 0.5f;
}

/* (its corner shapes, false when all round) */
static bool mask_shapes(const DisplayMask *m, float *K)
{
    bool any = false;
    for (int c = 0; c < 4; c++) {
        float s = m->stop_pos[4 + c];
        /* (to 1/256: the wire's 16 bits blur it; bevel 0 and round 1 exactly) */
        K[c] = s > 0.0f ? roundf((s * 33.0f - 16.5f) * 256.0f) / 256.0f : 1.0f;
        if (s > 0.0f) any = true;
    }
    return any;
}

/* How much of a pixel a half-plane covers, its centre at signed distance
 * d inside it. */
static float border_cov(float d)
{
    d += 0.5f;
    return d < 0.0f ? 0.0f : d > 1.0f ? 1.0f : d;
}

/* A layered mask (kind 12): its layers the kind 13 masks after it, the top one
 * first, each over those below by its operator (mask-composite). */
typedef struct { const uint8_t *src; int w, h, ch; } MaskTex;
static float layer_alpha_at(const DisplayMask *m, const MaskTex *t, float px, float py)
{
    if (!t->src || t->w <= 0 || t->h <= 0 || m->iw <= 0.0f || m->ih <= 0.0f) return 0.0f;
    if (px < m->x || py < m->y || px >= m->x + m->w || py >= m->y + m->h) return 0.0f;   /* (its clip) */
    float ux = px - m->ix, uy = py - m->iy;
    /* (repeat: bit 1 across, bit 2 down; the step from tile to tile in rx[0], rx[1]) */
    if ((m->repeat & 1) && m->rx[0] > 0.0f) ux -= floorf(ux / m->rx[0]) * m->rx[0];
    if ((m->repeat & 2) && m->rx[1] > 0.0f) uy -= floorf(uy / m->rx[1]) * m->rx[1];
    if (ux < 0.0f || uy < 0.0f || ux >= m->iw || uy >= m->ih) return 0.0f;
    int sx = (int)(ux / m->iw * (float)t->w), sy = (int)(uy / m->ih * (float)t->h);
    if (sx >= t->w) sx = t->w - 1;
    if (sy >= t->h) sy = t->h - 1;
    const uint8_t *s = t->src + ((size_t)sy * t->w + sx) * t->ch;
    float a = t->ch >= 4 ? s[3] / 255.0f : 1.0f;
    if (m->angle_deg > 0.5f)   /* (luminance) */
        a *= (t->ch >= 3 ? 0.2125f * s[0] + 0.7154f * s[1] + 0.0721f * s[2] : (float)s[0]) / 255.0f;
    return a;
}
static float layered_alpha_at(const DisplayMask *layers, const MaskTex *tex, int n, float px, float py)
{
    float acc = 0.0f;
    for (int k = n - 1; k >= 0; k--) {
        float s = layer_alpha_at(&layers[k], &tex[k], px, py), d = acc;
        int op = k == n - 1 ? 1 : layers[k].nstops;   /* (1 add, 2 subtract, 3 intersect, 4 exclude) */
        acc = op == 2 ? s * (1.0f - d) : op == 3 ? s * d : op == 4 ? s * (1.0f - d) + d * (1.0f - s) : s + d * (1.0f - s);
    }
    return acc;
}

/* Mask alpha at pixel centre (px, py): a linear gradient along the CSS
 * angle through the box, or an image's alpha (src: w x h x ch, NULL while
 * not decoded = transparent). */
static float mask_alpha_at(const DisplayMask *m, float px, float py,
                           const uint8_t *src, int sw, int sh, int sch)
{
    if (m->kind == 8 || m->kind == 9 || m->kind == 10) return 1.0f;   /* (a blend, a filter: painted as normal here) */
    if (m->kind == 2) {
        float rad = m->angle_deg * 3.14159265f / 180.0f;
        float dx = sinf(rad), dy = -cosf(rad);
        float line = fabsf(m->w * dx) + fabsf(m->h * dy);
        if (line <= 0.0f) return 1.0f;
        float t = ((px - (m->x + m->w * 0.5f)) * dx + (py - (m->y + m->h * 0.5f)) * dy) / line + 0.5f;
        if (t <= m->stop_pos[0]) return m->stop_alpha[0];
        for (int k = 1; k < m->nstops; k++) {
            if (t <= m->stop_pos[k]) {
                float span = m->stop_pos[k] - m->stop_pos[k - 1];
                float f = span > 0.0f ? (t - m->stop_pos[k - 1]) / span : 1.0f;
                return m->stop_alpha[k - 1] + (m->stop_alpha[k] - m->stop_alpha[k - 1]) * f;
            }
        }
        return m->stop_alpha[m->nstops - 1];
    }
    float K[4];
    if ((m->kind == 3 || m->kind == 4) && mask_shapes(m, K)) {
        static const float zero[4] = { 0, 0, 0, 0 };
        float outer = shaped_alpha(m->x, m->y, m->w, m->h, m->rx, m->ry, K, zero, px, py);
        if (m->kind == 3) return outer;
        return outer * (1.0f - shaped_alpha(m->x, m->y, m->w, m->h, m->rx, m->ry, K, m->border, px, py));
    }
    if (m->kind == 3)
        return rrect_alpha(m->x, m->y, m->w, m->h, m->rx, m->ry, px, py);
    if (m->kind == 6) {
        /* A border side, turned to be the top one: u along it from its
         * first corner, v in from its outer edge; a and c the widths of
         * the sides at its two ends, t its own. */
        const float *b = m->border;   /* top, right, bottom, left */
        int side = (int)(m->angle_deg + 0.5f) & 3;
        float u, v, len, a, c, t;
        if (side == 0) { u = px - m->x; v = py - m->y; len = m->w; a = b[3]; c = b[1]; t = b[0]; }
        else if (side == 2) { u = m->x + m->w - px; v = m->y + m->h - py; len = m->w; a = b[1]; c = b[3]; t = b[2]; }
        else if (side == 3) { u = m->y + m->h - py; v = px - m->x; len = m->h; a = b[2]; c = b[0]; t = b[3]; }
        else { u = py - m->y; v = m->x + m->w - px; len = m->h; a = b[0]; c = b[2]; t = b[1]; }
        if (t <= 0.0f) return 0.0f;
        float f0 = m->stop_pos[0] * t, f1 = m->stop_pos[1] * t;
        float cov = border_cov(v - f0) * border_cov(f1 - v);
        /* (an end not cut, stop_alpha 0 there: the side fills its corner) */
        if (m->stop_alpha[0] > 0.5f) cov *= border_cov(a > 0.0f ? (u * t - v * a) / sqrtf(a * a + t * t) : u);
        if (m->stop_alpha[1] > 0.5f) cov *= border_cov(c > 0.0f ? ((len - u) * t - v * c) / sqrtf(c * c + t * t) : len - u);
        return cov;
    }
    if (m->kind == 4) {
        /* Border ring: the rounded box minus its inset by the border
         * widths (inner radii shrink by the adjacent widths). */
        const float *b = m->border;   /* top, right, bottom, left */
        float irx[4] = { m->rx[0] - b[3], m->rx[1] - b[1], m->rx[2] - b[1], m->rx[3] - b[3] };
        float iry[4] = { m->ry[0] - b[0], m->ry[1] - b[0], m->ry[2] - b[2], m->ry[3] - b[2] };
        for (int k = 0; k < 4; k++) { if (irx[k] < 0.0f) irx[k] = 0.0f; if (iry[k] < 0.0f) iry[k] = 0.0f; }
        float outer = rrect_alpha(m->x, m->y, m->w, m->h, m->rx, m->ry, px, py);
        float inner = rrect_alpha(m->x + b[3], m->y + b[0], m->w - b[1] - b[3], m->h - b[0] - b[2], irx, iry, px, py);
        return outer * (1.0f - inner);
    }
    if (!src || sw <= 0 || sh <= 0 || m->iw <= 0.0f || m->ih <= 0.0f) return 0.0f;
    float u = (px - m->ix) / m->iw, v = (py - m->iy) / m->ih;
    /* (repeat: bit 1 across, bit 2 down) */
    if (m->repeat & 1) u -= floorf(u);
    else if (u < 0.0f || u >= 1.0f) return 0.0f;
    if (m->repeat & 2) v -= floorf(v);
    else if (v < 0.0f || v >= 1.0f) return 0.0f;
    int sx = (int)(u * (float)sw), sy = (int)(v * (float)sh);
    if (sx >= sw) sx = sw - 1;
    if (sy >= sh) sy = sh - 1;
    if (sch < 4) return 1.0f;
    return (float)src[((size_t)sy * sw + sx) * sch + 3] / 255.0f;
}

typedef struct {
    int x0, y0, x1, y1;
    RGB *saved;
    int mask;
} MaskLayer;

static uint8_t g_raster_bg = 255;
void raster_set_background(uint8_t v) { g_raster_bg = v; }

void raster_display_list_with(const DisplayList *dl, const RasterResources *res, uint8_t *rgb, int img_width,
                              int img_height) {
    MaskLayer layers[64];
    int nlayers = 0;
    size_t pixel_count = (size_t)img_width * (size_t)img_height;
    RGB *pixels = (RGB *)rgb;

    /* White background (raster_set_background). */
    for (size_t i = 0; i < pixel_count; i++) {
        pixels[i].r = g_raster_bg;
        pixels[i].g = g_raster_bg;
        pixels[i].b = g_raster_bg;
    }

    /* Glyph atlas pages, resolved when a glyph first references the page. */
    bool slot_seen[GLYPH_ATLAS_MAX_PAGES] = {0};
    const uint8_t *slot_atlas[GLYPH_ATLAS_MAX_PAGES] = {0};
    int slot_atlas_w[GLYPH_ATLAS_MAX_PAGES] = {0};
    int slot_atlas_h[GLYPH_ATLAS_MAX_PAGES] = {0};

    for (int i = 0; i < dl->count; i++) {
        const DisplayListCmd *cmd = &dl->cmds[i];
        int x0 = (int)floorf(cmd->x);
        int y0 = (int)floorf(cmd->y);
        int x1 = (int)floorf(cmd->x + cmd->w);
        int y1 = (int)floorf(cmd->y + cmd->h);

        if (cmd->type == DL_RECT || cmd->type == DL_BORDER) {
            /* The pixels [floor(x), ceil(x + w)), as a mask over the box
             * covers (fill_rect's ends are inclusive). */
            x1 = (int)ceilf(cmd->x + cmd->w) - 1;
            y1 = (int)ceilf(cmd->y + cmd->h) - 1;
        }
        if (cmd->type == DL_RECT) {
            if (x1 >= x0 && y1 >= y0)
                fill_rect(pixels, img_width, img_height,
                          x0, y0, x1, y1,
                          cmd->r, cmd->g, cmd->b, cmd->a);
        } else if (cmd->type == DL_BORDER) {
            float thickness = cmd->u.border.thickness;
            if (thickness <= 0) thickness = 1.0f;
            int t = (int)ceilf(thickness);
            for (int offset = 0; offset < t; offset++) {
                draw_rect_outline(pixels, img_width, img_height,
                                  x0 + offset, y0 + offset,
                                  x1 - offset, y1 - offset,
                                  cmd->r, cmd->g, cmd->b, cmd->a);
            }
        } else if (cmd->type == DL_GLYPH) {
            int slot = cmd->u.glyph.font_slot;
            if (slot < GLYPH_ATLAS_MAX_PAGES) {
                if (!slot_seen[slot]) {
                    slot_seen[slot] = true;
                    if (!res->atlas || !res->atlas(res->user, slot, &slot_atlas[slot], &slot_atlas_w[slot],
                                                   &slot_atlas_h[slot]))
                        slot_atlas[slot] = NULL;
                }
                if (slot_atlas[slot]) {
                    draw_glyph(pixels, img_width, img_height,
                               slot_atlas[slot], slot_atlas_w[slot],
                               slot_atlas_h[slot], cmd);
                }
            }
        } else if (cmd->type == DL_IMAGE) {
            draw_image(pixels, img_width, img_height, res, cmd);
        } else if (cmd->type == DL_SHADOW) {
            /* Blurred rounded rectangle: coverage from the signed distance
             * to its edge through a Gaussian (sigma = blur / 2), minus the
             * part under the box that casts it. */
            const DisplayMask *m = &dl->masks[cmd->u.mask_index];
            int sx0 = (int)floorf(cmd->x), sy0 = (int)floorf(cmd->y);
            int sx1 = (int)ceilf(cmd->x + cmd->w), sy1 = (int)ceilf(cmd->y + cmd->h);
            if (sx0 < 0) sx0 = 0;
            if (sy0 < 0) sy0 = 0;
            if (sx1 > img_width) sx1 = img_width;
            if (sy1 > img_height) sy1 = img_height;
            float sigma = m->blur * 0.5f;
            float hw = m->w * 0.5f, hh = m->h * 0.5f, cx = m->x + hw, cy = m->y + hh;
            for (int y = sy0; y < sy1; y++) {
                for (int x = sx0; x < sx1; x++) {
                    float px = (float)x + 0.5f, py = (float)y + 0.5f;
                    int c = px < cx ? (py < cy ? 0 : 3) : (py < cy ? 1 : 2);
                    float r = m->rx[c] < m->ry[c] ? m->rx[c] : m->ry[c];
                    if (r > hw) r = hw;
                    if (r > hh) r = hh;
                    float qx = fabsf(px - cx) - hw + r, qy = fabsf(py - cy) - hh + r;
                    float ox = qx > 0.0f ? qx : 0.0f, oy = qy > 0.0f ? qy : 0.0f;
                    float d = sqrtf(ox * ox + oy * oy) + (qx > qy ? (qx < 0.0f ? qx : 0.0f) : (qy < 0.0f ? qy : 0.0f)) - r;
                    float cov = sigma > 0.01f ? 0.5f * erfcf(d / (sigma * 1.41421356f))
                                              : (d <= -0.5f ? 1.0f : d >= 0.5f ? 0.0f : 0.5f - d);
                    cov *= 1.0f - rrect_alpha(m->ix, m->iy, m->iw, m->ih, m->ex_rx, m->ex_ry, px, py);
                    float a = cov * cmd->a;
                    if (a <= 0.002f) continue;
                    RGB *p = &pixels[(size_t)y * img_width + x];
                    p->r = (uint8_t)(p->r + ((float)(cmd->r * 255.0f) - p->r) * a + 0.5f);
                    p->g = (uint8_t)(p->g + ((float)(cmd->g * 255.0f) - p->g) * a + 0.5f);
                    p->b = (uint8_t)(p->b + ((float)(cmd->b * 255.0f) - p->b) * a + 0.5f);
                }
            }
        } else if (cmd->type == DL_MASK_BEGIN) {
            /* Remember what is under the masked box; MASK_END blends the
             * box's painting back over it by the mask's alpha. */
            const DisplayMask *m = &dl->masks[cmd->u.mask_index];
            MaskLayer *L = nlayers < 64 ? &layers[nlayers] : NULL;
            if (!L) continue;
            L->x0 = (int)floorf(m->x); L->y0 = (int)floorf(m->y);
            L->x1 = (int)ceilf(m->x + m->w); L->y1 = (int)ceilf(m->y + m->h);
            if (L->x0 < 0) L->x0 = 0;
            if (L->y0 < 0) L->y0 = 0;
            if (L->x1 > img_width) L->x1 = img_width;
            if (L->y1 > img_height) L->y1 = img_height;
            L->mask = cmd->u.mask_index;
            L->saved = NULL;
            if (L->x1 > L->x0 && L->y1 > L->y0) {
                int w = L->x1 - L->x0;
                L->saved = (RGB *)malloc((size_t)w * (size_t)(L->y1 - L->y0) * sizeof(RGB));
                for (int y = L->y0; L->saved && y < L->y1; y++)
                    memcpy(L->saved + (size_t)(y - L->y0) * w, pixels + (size_t)y * img_width + L->x0,
                           (size_t)w * sizeof(RGB));
            }
            nlayers++;
        } else if (cmd->type == DL_MASK_END) {
            if (nlayers == 0) continue;
            MaskLayer *L = &layers[--nlayers];
            const DisplayMask *m = &dl->masks[L->mask];
            int sw = 0, sh = 0, sch = 0;
            const uint8_t *src = NULL;
            if (m->kind == 1 && (!res->image || !res->image(res->user, m->image_handle, &src, &sw, &sh, &sch)))
                src = NULL;
            /* (a layered mask: its layers' images) */
            MaskTex lt[8];
            int nl = 0;
            if (m->kind == 12) {
                nl = m->nstops < 8 ? m->nstops : 8;
                if (L->mask + 1 + nl > dl->mask_count) nl = dl->mask_count - L->mask - 1;
                for (int k = 0; k < nl; k++) {
                    const DisplayMask *lm = &m[1 + k];
                    memset(&lt[k], 0, sizeof lt[k]);
                    if (lm->kind != 13) { nl = k; break; }
                    if (lm->image_handle < 0 || !res->image ||
                        !res->image(res->user, lm->image_handle, &lt[k].src, &lt[k].w, &lt[k].h, &lt[k].ch))
                        lt[k].src = NULL;
                }
            }
            int w = L->x1 - L->x0;
            for (int y = L->y0; L->saved && y < L->y1; y++) {
                for (int x = L->x0; x < L->x1; x++) {
                    float a = m->kind == 12 ? layered_alpha_at(m + 1, lt, nl, (float)x + 0.5f, (float)y + 0.5f)
                                            : mask_alpha_at(m, (float)x + 0.5f, (float)y + 0.5f, src, sw, sh, sch);
                    if (a >= 0.999f) continue;
                    RGB *cur = &pixels[(size_t)y * img_width + x];
                    const RGB *old = &L->saved[(size_t)(y - L->y0) * w + (x - L->x0)];
                    if (a < 0.0f) a = 0.0f;
                    cur->r = (uint8_t)(old->r + (cur->r - old->r) * a + 0.5f);
                    cur->g = (uint8_t)(old->g + (cur->g - old->g) * a + 0.5f);
                    cur->b = (uint8_t)(old->b + (cur->b - old->b) * a + 0.5f);
                }
            }
            free(L->saved);
        }
    }
    while (nlayers > 0) free(layers[--nlayers].saved);
}
