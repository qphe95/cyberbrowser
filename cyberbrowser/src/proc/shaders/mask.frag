#version 450
#extension GL_GOOGLE_include_directive : require
// A mask's end (gpu_vk.c): over the masked box, what was there before the
// mask began (saved) and what was drawn since (current) mix by the mask's
// alpha, as raster_cpu.c's DL_MASK_END does.  Drawn without blending.

#include "common.glsl"

layout(set = 1, binding = 0) uniform sampler2D mask_image;  // kind 1's image (else a 1 x 1 stand-in)
layout(set = 2, binding = 0) uniform sampler2D saved;
layout(set = 2, binding = 1) uniform sampler2D current;
// (a layered mask's layers, kind 12: the kind 13 masks after it, the top one first)
layout(set = 3, binding = 0) uniform sampler2D layer0;
layout(set = 3, binding = 1) uniform sampler2D layer1;
layout(set = 3, binding = 2) uniform sampler2D layer2;
layout(set = 3, binding = 3) uniform sampler2D layer3;
layout(set = 3, binding = 4) uniform sampler2D layer4;
layout(set = 3, binding = 5) uniform sampler2D layer5;
layout(set = 3, binding = 6) uniform sampler2D layer6;
layout(set = 3, binding = 7) uniform sampler2D layer7;

layout(location = 0) flat in int v_item;
layout(location = 0) out vec4 out_color;

// (saved and current hold the mask's box alone, from sx, sy and cx, cy in the target;
// tsize the target's: past a copy, nothing of the layer)
layout(push_constant) uniform MaskPush { layout(offset = 8) int sx; int sy; int cx; int cy; int tw; int th; } mpc;
vec4 fetch_saved(ivec2 q) {
    ivec2 p = q - ivec2(mpc.sx, mpc.sy), s = textureSize(saved, 0);
    return p.x < 0 || p.y < 0 || p.x >= s.x || p.y >= s.y ? vec4(0.0) : texelFetch(saved, p, 0);
}
vec4 fetch_current(ivec2 q) {
    ivec2 p = q - ivec2(mpc.cx, mpc.cy), s = textureSize(current, 0);
    return p.x < 0 || p.y < 0 || p.x >= s.x || p.y >= s.y ? vec4(0.0) : texelFetch(current, p, 0);
}

// (a polygon's corner k: in mask mi's twenty slots, ten corners a mask, the
// ones past ten in the kind 11 masks after it)
vec2 poly_pt(int mi, int k) {
    Mask c = masks[mi + k / 10];
    int f = 2 * (k % 10);
    float v[20];
    for (int j = 0; j < 4; j++) {
        v[j] = c.rx[j]; v[4 + j] = c.ry[j]; v[8 + j] = c.border[j]; v[12 + j] = c.ex_rx[j]; v[16 + j] = c.ex_ry[j];
    }
    return vec2(v[f], v[f + 1]);
}

// (layer k's texel at uv, 0 .. 1 across its tile: nearest, as raster_cpu.c's layer_alpha_at)
vec4 layer_fetch(int k, vec2 uv) {
    ivec2 ts;
    if (k == 0) { ts = textureSize(layer0, 0); return texelFetch(layer0, min(ivec2(uv * vec2(ts)), ts - 1), 0); }
    else if (k == 1) { ts = textureSize(layer1, 0); return texelFetch(layer1, min(ivec2(uv * vec2(ts)), ts - 1), 0); }
    else if (k == 2) { ts = textureSize(layer2, 0); return texelFetch(layer2, min(ivec2(uv * vec2(ts)), ts - 1), 0); }
    else if (k == 3) { ts = textureSize(layer3, 0); return texelFetch(layer3, min(ivec2(uv * vec2(ts)), ts - 1), 0); }
    else if (k == 4) { ts = textureSize(layer4, 0); return texelFetch(layer4, min(ivec2(uv * vec2(ts)), ts - 1), 0); }
    else if (k == 5) { ts = textureSize(layer5, 0); return texelFetch(layer5, min(ivec2(uv * vec2(ts)), ts - 1), 0); }
    else if (k == 6) { ts = textureSize(layer6, 0); return texelFetch(layer6, min(ivec2(uv * vec2(ts)), ts - 1), 0); }
    else if (k == 7) { ts = textureSize(layer7, 0); return texelFetch(layer7, min(ivec2(uv * vec2(ts)), ts - 1), 0); }
    return vec4(0.0);
}
// One layer's alpha at p: its image tiled from img by the steps in rx[0], rx[1],
// inside its clip (box); misc.x 1: by luminance.
float layer_alpha(int li, int k, vec2 p) {
    Mask m = masks[li];
    if (m.kind.x != 13 || m.kind.y == 0 || m.img.z <= 0.0 || m.img.w <= 0.0) return 0.0;
    if (p.x < m.box.x || p.y < m.box.y || p.x >= m.box.x + m.box.z || p.y >= m.box.y + m.box.w) return 0.0;
    float ux = p.x - m.img.x, uy = p.y - m.img.y;
    int rep = int(m.misc.z + 0.5);
    if ((rep & 1) != 0 && m.rx[0] > 0.0) ux -= floor(div_(ux, m.rx[0])) * m.rx[0];
    if ((rep & 2) != 0 && m.rx[1] > 0.0) uy -= floor(div_(uy, m.rx[1])) * m.rx[1];
    if (ux < 0.0 || uy < 0.0 || ux >= m.img.z || uy >= m.img.w) return 0.0;
    vec4 t = layer_fetch(k, vec2(div_(ux, m.img.z), div_(uy, m.img.w)));
    // (kind.y 2: an image the GPU drew, its colors premultiplied already)
    return m.misc.x > 0.5 ? (m.kind.y == 2 ? 1.0 : t.a) * dot(t.rgb, vec3(0.2125, 0.7154, 0.0721)) : t.a;
}

float mask_alpha(int mi, vec2 p) {
    Mask m = masks[mi];
    int kind = m.kind.x;
    if (kind == 12) {
        // layers from the bottom up, each over the rest by its operator (mask-composite):
        // misc.w 1 add, 2 subtract, 3 intersect, 4 exclude
        int n = min(min(int(m.misc.w + 0.5), 8), masks.length() - mi - 1);
        float acc = 0.0;
        for (int k = n - 1; k >= 0; k--) {
            float s = layer_alpha(mi + 1 + k, k, p), d = acc;
            int op = k == n - 1 ? 1 : int(masks[mi + 1 + k].misc.w + 0.5);
            acc = op == 2 ? s * (1.0 - d) : op == 3 ? s * d : op == 4 ? s * (1.0 - d) + d * (1.0 - s) : s + d * (1.0 - s);
        }
        return acc;
    }
    if (kind == 2) {
        float rad = m.misc.x * 3.14159265 / 180.0;
        float dx = sin(rad), dy = -cos(rad);
        float line = abs(m.box.z * dx) + abs(m.box.w * dy);
        if (line <= 0.0) return 1.0;
        float t = ((p.x - (m.box.x + m.box.z * 0.5)) * dx + (p.y - (m.box.y + m.box.w * 0.5)) * dy) / line + 0.5;
        int n = int(m.misc.w);
        if (t <= stop_pos(m, 0)) return stop_alpha(m, 0);
        for (int k = 1; k < n; k++) {
            if (t <= stop_pos(m, k)) {
                float span = stop_pos(m, k) - stop_pos(m, k - 1);
                float f = span > 0.0 ? (t - stop_pos(m, k - 1)) / span : 1.0;
                return stop_alpha(m, k - 1) + (stop_alpha(m, k) - stop_alpha(m, k - 1)) * f;
            }
        }
        return stop_alpha(m, n - 1);
    }
    if ((kind == 3 || kind == 4) && (m.stop_pos1.x > 0.0 || m.stop_pos1.y > 0.0 || m.stop_pos1.z > 0.0 || m.stop_pos1.w > 0.0)) {
        // (corner-shape: K per corner, (K + 16.5) / 33, 0 round)
        vec4 K = vec4(1.0);
        for (int c = 0; c < 4; c++) {
            float s = m.stop_pos1[c];
            if (s > 0.0) K[c] = floor((s * 33.0 - 16.5) * 256.0 + 0.5) / 256.0;   // (to 1/256, as raster_cpu.c)
        }
        float outer = shaped_alpha(m.box, m.rx, m.ry, K, vec4(0.0), p);
        if (kind == 3) return outer;
        return outer * (1.0 - shaped_alpha(m.box, m.rx, m.ry, K, m.border, p));
    }
    if (kind == 3) return rrect_alpha(m.box, m.rx, m.ry, p);
    if (kind == 7) {
        // A polygon (clip-path): up to ten corners from the box's corner,
        // x y pairs through rx, ry, border, ex_rx, ex_ry; misc.y their
        // count; misc.x 1 for evenodd, else nonzero.
        int n = min(int(m.misc.y + 0.5), 128);
        // (as many as there are kind 11 masks for)
        int total = masks.length();
        for (int k = 10; k < n; k += 10)
            if (mi + k / 10 >= total || masks[mi + k / 10].kind.x != 11) { n = k; break; }
        vec2 q = p - m.box.xy;
        int wind = 0;
        bool odd = false;
        float dmin = 1e9;   // (the nearest edge: about a pixel of anti-aliasing)
        for (int i = 0; i < n; i++) {
            int j = i + 1 < n ? i + 1 : 0;
            vec2 a = poly_pt(mi, i), b = poly_pt(mi, j);
            vec2 e = b - a, w = q - a;
            float ee = dot(e, e);
            vec2 nearest = ee > 0.0 ? a + e * clamp(dot(w, e) / ee, 0.0, 1.0) : a;
            float dd = length(q - nearest);
            // (subpaths, misc.z: a join gone over both ways is no edge)
            if (m.misc.z > 0.5 && dd < 1.0 && dd < dmin)
                for (int k2 = 0; k2 < n; k2++) {
                    int j2 = k2 + 1 < n ? k2 + 1 : 0;
                    if (poly_pt(mi, k2) == b && poly_pt(mi, j2) == a) { dd = 1e9; break; }
                }
            dmin = min(dmin, dd);
            if ((a.y <= q.y) != (b.y <= q.y)) {
                // (q left of the edge's crossing, by the cross product: exact on it)
                float cr = w.x * e.y - w.y * e.x;
                if (e.y > 0.0 ? cr < 0.0 : cr > 0.0) { odd = !odd; wind += b.y > a.y ? 1 : -1; }
            }
        }
        bool in_ = m.misc.x > 0.5 ? odd : wind != 0;
        return clamp(0.5 + (in_ ? dmin : -dmin), 0.0, 1.0);
    }
    if (kind == 6) {
        // A border side, as raster_cpu.c's kind 6: turned to be the top one.
        vec4 b = m.border;      // top, right, bottom, left
        int sd = int(m.misc.x + 0.5);
        int side = sd & 3;
        // (side + 4, a wedge: a side of a rounded border, its box the whole
        // border box; past its own width it goes on inward between its two
        // diagonals, to where it meets the opposite side, for the ring
        // around it to cut: the rounded corners' curves are all its)
        bool wedge = sd >= 4;
        float u, v, len, a, c, t;
        if (side == 0) { u = p.x - m.box.x; v = p.y - m.box.y; len = m.box.z; a = b[3]; c = b[1]; t = b[0]; }
        else if (side == 2) { u = m.box.x + m.box.z - p.x; v = m.box.y + m.box.w - p.y; len = m.box.z; a = b[1]; c = b[3]; t = b[2]; }
        else if (side == 3) { u = m.box.y + m.box.w - p.y; v = p.x - m.box.x; len = m.box.w; a = b[2]; c = b[0]; t = b[3]; }
        else { u = p.y - m.box.y; v = m.box.x + m.box.z - p.x; len = m.box.w; a = b[0]; c = b[2]; t = b[1]; }
        if (t <= 0.0) return 0.0;
        float f0 = stop_pos(m, 0) * t, f1 = stop_pos(m, 1) * t;
        float far_ = f1;
        if (wedge) {
            float span = side == 0 || side == 2 ? m.box.w : m.box.z;
            float opp = side == 0 ? b[2] : side == 2 ? b[0] : side == 1 ? b[3] : b[1];
            far_ = span * t / max(t + opp, 1e-4);
        }
        float cov = clamp(v - f0 + 0.5, 0.0, 1.0) * clamp(far_ - v + 0.5, 0.0, 1.0);
        // (an end not cut, stop_alpha 0 there: the side fills its corner;
        // a wedge past its width cut there too, a pixel past the diagonal:
        // its neighbour, cut on it, the same color, no seam between them)
        bool past = wedge && v > t;
        bool cut0 = stop_alpha(m, 0) > 0.5, cut1 = stop_alpha(m, 1) > 0.5;
        if (cut0 || past) cov *= clamp((a > 0.0 ? (u * t - v * a) / sqrt(a * a + t * t) : u) + (cut0 ? 0.5 : 1.5), 0.0, 1.0);
        if (cut1 || past) cov *= clamp((c > 0.0 ? ((len - u) * t - v * c) / sqrt(c * c + t * t) : len - u) + (cut1 ? 0.5 : 1.5), 0.0, 1.0);
        return cov;
    }
    if (kind == 4) {
        vec4 b = m.border;      // top, right, bottom, left
        vec4 irx = max(vec4(m.rx[0] - b[3], m.rx[1] - b[1], m.rx[2] - b[1], m.rx[3] - b[3]), 0.0);
        vec4 iry = max(vec4(m.ry[0] - b[0], m.ry[1] - b[0], m.ry[2] - b[2], m.ry[3] - b[2]), 0.0);
        float outer = rrect_alpha(m.box, m.rx, m.ry, p);
        float inner = rrect_alpha(vec4(m.box.x + b[3], m.box.y + b[0], m.box.z - b[1] - b[3], m.box.w - b[0] - b[2]),
                                  irx, iry, p);
        return outer * (1.0 - inner);
    }
    // kind 1: an image's alpha (none: transparent).
    if (m.kind.y == 0 || m.img.z <= 0.0 || m.img.w <= 0.0) return 0.0;
    ivec2 ts = textureSize(mask_image, 0);
    float u = div_(p.x - m.img.x, m.img.z), v = div_(p.y - m.img.y, m.img.w);
    // (repeat: bit 1 across, bit 2 down)
    int rep = int(m.misc.z + 0.5);
    if ((rep & 1) != 0) u -= floor(u);
    else if (u < 0.0 || u >= 1.0) return 0.0;
    if ((rep & 2) != 0) v -= floor(v);
    else if (v < 0.0 || v >= 1.0) return 0.0;
    int sx = min(int(u * float(ts.x)), ts.x - 1), sy = min(int(v * float(ts.y)), ts.y - 1);
    return texelFetch(mask_image, ivec2(sx, sy), 0).a;
}

// A separable blend mode's B(cb, cs) (Compositing 1 5.3), by mode 1 .. 11.
float blend1(int mode, float b, float s) {
    if (mode == 1) return b * s;
    if (mode == 2) return b + s - b * s;
    if (mode == 3) return b <= 0.5 ? 2.0 * b * s : 1.0 - 2.0 * (1.0 - b) * (1.0 - s);
    if (mode == 4) return min(b, s);
    if (mode == 5) return max(b, s);
    if (mode == 6) return b <= 0.0 ? 0.0 : s >= 1.0 ? 1.0 : min(1.0, b / (1.0 - s));
    if (mode == 7) return b >= 1.0 ? 1.0 : s <= 0.0 ? 0.0 : 1.0 - min(1.0, (1.0 - b) / s);
    if (mode == 8) return s <= 0.5 ? 2.0 * b * s : 1.0 - 2.0 * (1.0 - b) * (1.0 - s);
    if (mode == 9) {
        if (s <= 0.5) return b - (1.0 - 2.0 * s) * b * (1.0 - b);
        float d = b <= 0.25 ? ((16.0 * b - 12.0) * b + 4.0) * b : sqrt(b);
        return b + (2.0 * s - 1.0) * (d - b);
    }
    if (mode == 10) return abs(b - s);
    if (mode == 11) return b + s - 2.0 * b * s;
    return s;
}
float lum_(vec3 c) { return 0.3 * c.r + 0.59 * c.g + 0.11 * c.b; }
vec3 clipc_(vec3 c) {
    float l = lum_(c), n = min(min(c.r, c.g), c.b), x = max(max(c.r, c.g), c.b);
    if (n < 0.0) c = l + (c - l) * l / (l - n);
    if (x > 1.0) c = l + (c - l) * (1.0 - l) / (x - l);
    return c;
}
vec3 setlum_(vec3 c, float l) { return clipc_(c + (l - lum_(c))); }
float sat_(vec3 c) { return max(max(c.r, c.g), c.b) - min(min(c.r, c.g), c.b); }
vec3 setsat_(vec3 c, float s) {
    float mx = max(max(c.r, c.g), c.b), mn = min(min(c.r, c.g), c.b);
    if (mx <= mn) return vec3(0.0);
    return (c - mn) * s / (mx - mn);
}
vec3 blend3(int mode, vec3 b, vec3 s) {
    if (mode == 12) return setlum_(setsat_(s, sat_(b)), lum_(b));
    if (mode == 13) return setlum_(setsat_(b, sat_(s)), lum_(b));
    if (mode == 14) return setlum_(s, lum_(b));
    if (mode == 15) return setlum_(b, lum_(s));
    return vec3(blend1(mode, b.r, s.r), blend1(mode, b.g, s.g), blend1(mode, b.b, s.b));
}

// (the layer's own pixels: past them the texture holds nothing of it)
ivec4 g_lq = ivec4(-1000000, -1000000, 1000000, 1000000);
bool in_lq(ivec2 q) { return q.x >= g_lq.x && q.y >= g_lq.y && q.x < g_lq.z && q.y < g_lq.w; }

// A Gaussian of deviation sigma around pix, of the layer (or what was under it): every
// pixel while that's few, else a coarser grid of at most 17 x 17.
vec4 blur_at(bool from_saved, ivec2 pix, float sigma, vec4 box) {
    int r = int(ceil(sigma * 3.0));
    int step = max(1, (2 * r + 1) / 17);
    vec4 sum = vec4(0.0);
    float tot = 0.0;
    ivec2 sz = ivec2(mpc.tw, mpc.th);
    // (coarse: the grid shifted per pixel, noise rather than a lattice)
    ivec2 jit = ivec2(0);
    if (step > 1) {
        float n = fract(52.9829189 * fract(dot(vec2(pix), vec2(0.06711056, 0.00583715))));
        jit = ivec2(int(n * float(step)), int(fract(n * 7.0) * float(step)));
    }
    for (int j = -r; j <= r; j += step)
        for (int i = -r; i <= r; i += step) {
            ivec2 d = ivec2(i, j) + jit;
            ivec2 q = pix + d;
            float w = exp(-0.5 * float(d.x * d.x + d.y * d.y) / (sigma * sigma));
            tot += w;
            // (a backdrop's edges mirror, what's past them being no part of it)
            if (from_saved) {
                int x0 = int(box.x), y0 = int(box.y), x1 = int(box.x + box.z) - 1, y1 = int(box.y + box.w) - 1;
                if (q.x < x0) q.x = min(2 * x0 - q.x, x1);
                if (q.x > x1) q.x = max(2 * x1 - q.x, x0);
                if (q.y < y0) q.y = min(2 * y0 - q.y, y1);
                if (q.y > y1) q.y = max(2 * y1 - q.y, y0);
            }
            if (q.x < 0 || q.y < 0 || q.x >= sz.x || q.y >= sz.y) continue;
            if (!from_saved && !in_lq(q)) continue;
            vec4 c = from_saved ? fetch_saved(q) : fetch_current(q);
            if (from_saved) c = vec4(c.rgb * c.a, c.a);
            sum += c * w;
        }
    return tot > 0.0 ? sum / tot : vec4(0.0);
}

void main() {
    Item it = items[v_item];
    ivec2 pix = ivec2(gl_FragCoord.xy);
    vec4 cur = fetch_current(pix);
    Mask bm = masks[it.info.y];
    if (bm.kind.x == 9 || bm.kind.x == 10) {
        // filter: cur is the subtree alone (premultiplied); its functions in turn, then over old.
        // backdrop-filter (10): the functions on old within the box instead, cur over that.
        vec4 old0 = fetch_saved(pix);
        bool back = bm.kind.x == 10;
        if (it.xf1.z == 0.0) g_lq = it.quad;
        // (a clip outside the filter: past it, what was there)
        if (bm.ex_rx[2] > bm.ex_rx[0] || bm.ex_rx[3] > bm.ex_rx[1]) {
            vec2 cp = vec2(pix) + 0.5;
            if (cp.x < bm.ex_rx[0] || cp.y < bm.ex_rx[1] || cp.x >= bm.ex_rx[2] || cp.y >= bm.ex_rx[3]) { out_color = old0; return; }
        }
        vec2 pp = vec2(pix) + 0.5;
        bool inbox = pp.x >= bm.box.x && pp.y >= bm.box.y && pp.x < bm.box.x + bm.box.z && pp.y < bm.box.y + bm.box.w;
        vec4 fg = cur;
        vec4 src = back ? vec4(old0.rgb * old0.a, old0.a) : cur;
        if (back && !inbox) {
            float ab = fg.a + old0.a * (1.0 - fg.a);
            vec3 cb2 = fg.rgb + old0.rgb * old0.a * (1.0 - fg.a);
            out_color = vec4(ab > 0.0 ? cb2 / ab : vec3(0.0), ab);
            return;
        }
        int n = min(int(bm.misc.w + 0.5), 8);
        float amt[8] = float[8](bm.rx[0], bm.rx[1], bm.rx[2], bm.rx[3], bm.ry[0], bm.ry[1], bm.ry[2], bm.ry[3]);
        for (int k = 0; k < n; k++) {
            int t = int(stop_pos(bm, k) * 32.0 + 0.5);
            float a = amt[k];
            vec3 c = src.a > 0.0 ? src.rgb / src.a : vec3(0.0);
            if (t == 1) {
                float s = 1.0 - a;
                mat3 m = mat3(0.2126 + 0.7874 * s, 0.2126 - 0.2126 * s, 0.2126 - 0.2126 * s,
                              0.7152 - 0.7152 * s, 0.7152 + 0.2848 * s, 0.7152 - 0.7152 * s,
                              0.0722 - 0.0722 * s, 0.0722 - 0.0722 * s, 0.0722 + 0.9278 * s);
                c = m * c;
            } else if (t == 2) {
                float s = 1.0 - a;
                mat3 m = mat3(0.393 + 0.607 * s, 0.349 - 0.349 * s, 0.272 - 0.272 * s,
                              0.769 - 0.769 * s, 0.686 + 0.314 * s, 0.534 - 0.534 * s,
                              0.189 - 0.189 * s, 0.168 - 0.168 * s, 0.131 + 0.869 * s);
                c = m * c;
            } else if (t == 3) {
                mat3 m = mat3(0.213 + 0.787 * a, 0.213 - 0.213 * a, 0.213 - 0.213 * a,
                              0.715 - 0.715 * a, 0.715 + 0.285 * a, 0.715 - 0.715 * a,
                              0.072 - 0.072 * a, 0.072 - 0.072 * a, 0.072 + 0.928 * a);
                c = m * c;
            } else if (t == 4) {
                float r = a * 3.14159265 / 180.0, cs = cos(r), sn = sin(r);
                mat3 m = mat3(0.213 + cs * 0.787 - sn * 0.213, 0.213 - cs * 0.213 + sn * 0.143, 0.213 - cs * 0.213 - sn * 0.787,
                              0.715 - cs * 0.715 - sn * 0.715, 0.715 + cs * 0.285 + sn * 0.140, 0.715 - cs * 0.715 + sn * 0.715,
                              0.072 - cs * 0.072 + sn * 0.928, 0.072 - cs * 0.072 - sn * 0.283, 0.072 + cs * 0.928 + sn * 0.072);
                c = m * c;
            } else if (t == 5) {
                c = c * (1.0 - a) + (1.0 - c) * a;
            } else if (t == 6) {
                src.a *= a;
            } else if (t == 7) {
                c = c * a;
            } else if (t == 8) {
                c = (c - 0.5) * a + 0.5 + 0.0005;   // (0.5 lands on 128, as 0.5 in an sRGB color does)
            } else if (t == 9) {
                // blur: of what the layer holds (functions before it in the list not seen)
                if (a > 0.0) {
                    src = blur_at(back, pix, a, bm.box);
                }
                continue;
            } else if (t == 10) {
                // drop-shadow: the alpha moved by the offsets, in its color, under it
                ivec2 sp = ivec2(floor(vec2(pix) - vec2(bm.img.x, bm.img.y) + 0.5));   // (floor: left of 0 is -1, not 0)
                float sa = (bm.misc.y > 0.0 ? blur_at(false, sp, bm.misc.y, bm.box).a : (in_lq(sp) ? fetch_current(sp).a : 0.0)) * bm.border.a / 255.0;
                vec4 sh = vec4(bm.border.rgb / 255.0 * sa, sa);
                vec4 pre = vec4(clamp(c, 0.0, 1.0) * src.a, src.a);
                vec4 o = pre + sh * (1.0 - pre.a);
                src = o;
                continue;
            }
            c = clamp(c, 0.0, 1.0);
            src = vec4(c * src.a, src.a);
        }
        if (back) {
            // (in its rounded corners only)
            float ra = rrect_alpha(bm.box, bm.border, bm.ex_ry, vec2(pix) + 0.5);
            if (ra < 1.0) src = mix(vec4(old0.rgb * old0.a, old0.a), src, ra);
            // (the box's opacity: the filtered backdrop that much see-through, misc.x 1 - opacity)
            if (bm.misc.x > 0.0) src = mix(src, vec4(old0.rgb * old0.a, old0.a), clamp(bm.misc.x, 0.0, 1.0));
            // the subtree over the filtered backdrop
            float ab = fg.a + src.a * (1.0 - fg.a);
            vec3 cb2 = fg.rgb + src.rgb * (1.0 - fg.a);
            out_color = vec4(ab > 0.0 ? cb2 / ab : vec3(0.0), ab);
            return;
        }
        // over what was there (premultiplied in, straight out as the canvas keeps it)
        float ao = src.a + old0.a * (1.0 - src.a);
        vec3 co = src.rgb + old0.rgb * old0.a * (1.0 - src.a);
        out_color = vec4(ao > 0.0 ? co / ao : vec3(0.0), ao);
        return;
    }
    if (bm.kind.x == 8) {
        // mix-blend-mode: cur is the subtree alone (premultiplied), old what's under it.
        vec4 old0 = fetch_saved(pix);
        float as = cur.a, ab = old0.a;
        if (as <= 0.0) { out_color = old0; return; }
        vec3 cs = cur.rgb / as, cb = ab > 0.0 ? old0.rgb / ab : vec3(0.0);
        int mode = int(bm.misc.x + 0.5);
        vec3 mixed = mode == 16 ? min(cb * ab + cs * as, vec3(1.0)) : (1.0 - ab) * cs + ab * blend3(mode, cb, cs);
        if (mode == 16) { out_color = vec4(mixed, min(1.0, as + ab)); return; }
        float ao = as + ab * (1.0 - as);
        vec3 co = as * mixed + (1.0 - as) * ab * cb;   // premultiplied
        out_color = vec4(ao > 0.0 ? co / ao : vec3(0.0), ao);
        return;
    }
    float a = mask_alpha(it.info.y, item_point(it, vec2(pix) + 0.5));
    if (a >= 0.999) { out_color = cur; return; }
    vec4 old = fetch_saved(pix);
    out_color = old + (cur - old) * max(a, 0.0);
}
