#version 450
#extension GL_GOOGLE_include_directive : require
// The GPU process's records (gpu_vk.c): rectangles, border rings, glyphs,
// images and box shadows, as raster_cpu.c paints them, blended over the
// target with the record's alpha.

#include "common.glsl"

layout(set = 1, binding = 0) uniform sampler2D tex;     // the glyph atlas or image, if the record has one
layout(set = 1, binding = 1) uniform sampler2D tex_mips;    // (an image's: premultiplied, with its mipmaps, trilinear)

layout(location = 0) flat in int v_item;
layout(location = 0) out vec4 out_color;

const int RECT = 0, BORDER = 1, GLYPH = 2, IMAGE = 3, SHADOW = 6;

// The image's texel at t (in texels; clamped to its part lim and the
// texture), premultiplied.
bool g_pm = false;   // (the image's texels premultiplied already: one the GPU drew, info.z 1)
vec4 image_texel(ivec2 t, vec4 lim, ivec2 ts) {
    ivec2 lo = max(ivec2(floor(lim.xy)), ivec2(0)), hi = min(ivec2(ceil(lim.zw)) - 1, ts - 1);
    vec4 c = texelFetch(tex, clamp(t, lo, max(lo, hi)), 0);
    return g_pm ? c : vec4(c.rgb * c.a, c.a);
}

// Bilinear at point t (texels), premultiplied.
vec4 image_bilinear(vec2 t, vec4 lim, ivec2 ts) {
    t = clamp(t, lim.xy + 0.5, max(lim.xy + 0.5, lim.zw - 0.5));
    vec2 f = t - 0.5;
    ivec2 i = ivec2(floor(f));
    vec2 w = f - vec2(i);
    vec4 a = image_texel(i, lim, ts), b = image_texel(i + ivec2(1, 0), lim, ts);
    vec4 c = image_texel(i + ivec2(0, 1), lim, ts), d = image_texel(i + ivec2(1, 1), lim, ts);
    return mix(mix(a, b, w.x), mix(c, d, w.x), w.y);
}

// An image scaled smoothly, as browsers draw one: the pixel at offset o
// (px) from the box's corner covers k texels each way of the part lim;
// enlarged, bilinear at its center; shrunk, the average of up to 8 x 8
// bilinear samples spread over it.  Straight (not premultiplied) out.
vec4 image_smooth(vec4 lim, vec2 o, vec2 k, ivec2 ts) {
    int nx = clamp(int(ceil(k.x - 1e-3)), 1, 8), ny = clamp(int(ceil(k.y - 1e-3)), 1, 8);
    vec2 f0 = lim.xy + o * k;
    vec4 sum = vec4(0.0);
    for (int y = 0; y < ny; y++)
        for (int x = 0; x < nx; x++)
            sum += image_bilinear(f0 + vec2((float(x) + 0.5) / float(nx), (float(y) + 0.5) / float(ny)) * k, lim, ts);
    sum /= float(nx * ny);
    return sum.a > 0.0 ? vec4(sum.rgb / sum.a, sum.a) : vec4(0.0);
}

void main() {
    Item it = items[v_item];
    ivec2 pix = ivec2(gl_FragCoord.xy);
    vec2 p = vec2(pix) + 0.5;
    float edge_cov = 1.0;
    if (it.xf1.z >= 0.5) {
        // (transformed: the pixel's centre where the record has it; its
        // edges' coverage by the pixel's distance from them on the target)
        p = item_point(it, p);
        vec4 e = it.info.x == 0 ? vec4(it.rect.xy, it.rect.xy + it.rect.zw) : vec4(it.lquad);
        float sx = max(length(vec2(it.xf0.x, it.xf0.z)), 1e-6), sy = max(length(vec2(it.xf0.y, it.xf0.w)), 1e-6);
        float dx = min(p.x - e.x, e.z - p.x) / sx, dy = min(p.y - e.y, e.w - p.y) / sy;
        // (hard edges where the transform keeps them axis-aligned: antialiased
        // ones matched fewer references; rotated or skewed ones antialiased,
        // as borders' diagonal joins and polygons are)
        bool axis = abs(it.xf0.y) < 1e-4 && abs(it.xf0.z) < 1e-4;
        edge_cov = axis ? (dx >= 0.0 && dy >= 0.0 ? 1.0 : 0.0) : clamp(dx + 0.5, 0.0, 1.0) * clamp(dy + 0.5, 0.0, 1.0);
        if (edge_cov <= 0.0) discard;
        p = clamp(p, vec2(it.lquad.xy) + 0.001, vec2(it.lquad.zw) - 0.001);
        pix = ivec2(floor(p));
    }
    int type = it.info.x;
    float a = it.color.a;
    vec3 rgb = it.color.rgb;
    if (type == BORDER) {
        // Rings 0 .. t-1 inward, each its four edges (corners twice), each
        // blended in turn: the coverage that many blends add up to.
        int x0 = int(floor(it.rect.x)), y0 = int(floor(it.rect.y));
        int x1 = int(floor(it.rect.x + it.rect.z)), y1 = int(floor(it.rect.y + it.rect.w));
        int n = 0;
        for (int k = 0; k < it.info.z; k++) {
            int ax0 = x0 + k, ay0 = y0 + k, ax1 = x1 - k, ay1 = y1 - k;
            bool in_x = pix.x >= min(ax0, ax1) && pix.x <= max(ax0, ax1);
            bool in_y = pix.y >= min(ay0, ay1) && pix.y <= max(ay0, ay1);
            if (pix.y == ay0 && in_x) n++;
            if (pix.y == ay1 && in_x) n++;
            if (pix.x == ax0 && in_y) n++;
            if (pix.x == ax1 && in_y) n++;
        }
        if (n == 0) discard;
        a = a >= 1.0 ? 1.0 : 1.0 - pow(1.0 - a, float(n));
    } else if (type == GLYPH) {
        ivec2 ts = textureSize(tex, 0);
        float v = div_(p.y - it.rect.y, it.rect.w), u = div_(p.x - it.rect.x, it.rect.z);
        // (turned a quarter: clockwise its top to the right, the other way to the left)
        if (it.info.w == 1) { float t = u; u = v; v = 1.0 - t; }
        else if (it.info.w == 2) { float t = u; u = 1.0 - v; v = t; }
        int sy = clamp(int(floor((it.uv.y + v * (it.uv.w - it.uv.y)) * float(ts.y))), 0, ts.y - 1);
        int sx = clamp(int(floor((it.uv.x + u * (it.uv.z - it.uv.x)) * float(ts.x))), 0, ts.x - 1);
        float c = texelFetch(tex, ivec2(sx, sy), 0).r;
        if (c <= 0.0) discard;
        // (the coverage as Chrome's Skia makes it for the text's luminance, SkMaskGamma: light text on dark
        // heavier than its raw coverage, dark text on light about as it is; gamma 1.95 and contrast 1 fit
        // Chrome's ink on Windows, black on white to white on black)
        {
            float L = clamp(dot(rgb, vec3(0.2126, 0.7152, 0.0722)), 0.0, 1.0);
            const float G = 1.95;
            float dst = 1.0 - L, linSrc = pow(L, G), linDst = pow(dst, G);
            float s = c + (1.0 - c) * linDst * c;
            if (abs(L - dst) >= 1.0 / 256.0) {
                float o = pow(linSrc * s + (1.0 - s) * linDst, 1.0 / G);
                c = clamp((o - dst) / (L - dst), 0.0, 1.0);
            } else c = s;
        }
        a *= c;
    } else if (type == IMAGE) {
        g_pm = it.info.z == 1;
        ivec2 ts = textureSize(tex, 0);
        // (at the pixel's center, in the image's part uv names)
        int dx0 = int(floor(it.rect.x)), dy0 = int(floor(it.rect.y));
        // (texels to a pixel, each way: drawn at its own size, or pixelated, by
        // the texel under the pixel's center; else smoothly, image_smooth)
        float kx = it.rect.z > 0.0 ? (it.uv.z - it.uv.x) * float(ts.x) / it.rect.z : 1.0;
        float ky = it.rect.w > 0.0 ? (it.uv.w - it.uv.y) * float(ts.y) / it.rect.w : 1.0;
        vec4 s;
        // (a layer the compositor moves, transformed: sampled smoothly though texel for texel)
        bool moved = it.color.g >= 0.5 && it.xf1.z >= 0.5;
        if (it.color.r >= 0.5 || (!moved && abs(kx - 1.0) < 1e-3 && abs(ky - 1.0) < 1e-3)) {
            float v = it.rect.w > 0.0 ? div_(float(pix.y - dy0) + 0.5, it.rect.w) : 0.0;
            float u = it.rect.z > 0.0 ? div_(float(pix.x - dx0) + 0.5, it.rect.z) : 0.0;
            v = it.uv.y + v * (it.uv.w - it.uv.y);
            u = it.uv.x + u * (it.uv.z - it.uv.x);
            int sy = clamp(int(floor(v * float(ts.y))), 0, ts.y - 1);
            int sx = clamp(int(floor(u * float(ts.x))), 0, ts.x - 1);
            s = texelFetch(tex, ivec2(sx, sy), 0);
            if (g_pm) s = s.a > 0.0 ? vec4(s.rgb / s.a, s.a) : vec4(0.0);
        } else if ((kx > 2.0 + 1e-3 || ky > 2.0 + 1e-3) && it.uv.x <= 0.0 && it.uv.y <= 0.0 && it.uv.z >= 1.0 && it.uv.w >= 1.0) {
            // (shrunk past half: its mipmaps at the level for the texels a pixel covers, trilinear;
            // less, or a part of it (a sprite, a border-image slice: mipmaps would take in what is
            // around it), image_smooth's bilinear samples kept inside the part)
            float v = it.rect.w > 0.0 ? div_(float(pix.y - dy0) + 0.5, it.rect.w) : 0.0;
            float u = it.rect.z > 0.0 ? div_(float(pix.x - dx0) + 0.5, it.rect.z) : 0.0;
            vec2 uv = vec2(it.uv.x + u * (it.uv.z - it.uv.x), it.uv.y + v * (it.uv.w - it.uv.y));
            vec4 m = textureLod(tex_mips, uv, log2(max(max(kx, ky), 1.0)));
            s = m.a > 0.0 ? vec4(m.rgb / m.a, m.a) : vec4(0.0);
        } else {
            // (enlarged, or shrunk to no less than half: bilinear samples)
            vec4 lim = vec4(it.uv.x * float(ts.x), it.uv.y * float(ts.y), it.uv.z * float(ts.x), it.uv.w * float(ts.y));
            s = image_smooth(lim, vec2(float(pix.x - dx0), float(pix.y - dy0)), vec2(kx, ky), ts);
        }
        // (compositing a tab's layers, gpu_vk.c: blue, the page's, opaque; green, the
        // fixed one's, its colors premultiplied)
        if (it.color.b >= 0.5) s.a = 1.0;
        if (s.a <= 0.0) discard;
        rgb = it.color.g >= 0.5 ? s.rgb / s.a : s.rgb;
        a = s.a;
        if (it.color.g >= 0.5) a *= it.color.a;     // (a layer's opacity)
    } else if (type == SHADOW) {
        Mask m = masks[it.info.y];
        float sigma = m.misc.y * 0.5;
        float hw = m.box.z * 0.5, hh = m.box.w * 0.5, cx = m.box.x + hw, cy = m.box.y + hh;
        int c = p.x < cx ? (p.y < cy ? 0 : 3) : (p.y < cy ? 1 : 2);
        float r = min(min(m.rx[c], m.ry[c]), min(hw, hh));
        float qx = abs(p.x - cx) - hw + r, qy = abs(p.y - cy) - hh + r;
        float ox = max(qx, 0.0), oy = max(qy, 0.0);
        float d = sqrt(ox * ox + oy * oy) + (qx > qy ? min(qx, 0.0) : min(qy, 0.0)) - r;
        float cov = sigma > 0.01 ? 0.5 * erfc_(d / (sigma * 1.41421356))
                                 : (d <= -0.5 ? 1.0 : d >= 0.5 ? 0.0 : 0.5 - d);
        cov *= 1.0 - rrect_alpha(m.img, m.ex_rx, m.ex_ry, p);
        a = cov * it.color.a;
        if (a <= 0.002) discard;
    }
    a *= edge_cov;
    // (a rounded rectangle's clip drawn with the record, gpu_vk.c: its coverage)
    if (type != SHADOW && it.info.y > 0) {
        Mask cm = masks[it.info.y - 1];
        a *= rrect_alpha(cm.box, cm.rx, cm.ry, p);
    }
    if (a <= 0.0) discard;
    // (on the 8-bit grid, halves up: the blend's own rounding of 1/2 is the hardware's)
    out_color = vec4(rgb, floor(min(a, 1.0) * 255.0 + 0.5) / 255.0);
}
