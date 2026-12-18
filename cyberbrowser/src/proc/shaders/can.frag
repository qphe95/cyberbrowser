#version 450
// 2D canvases (TG_CANVAS, gpu_vk.c vk_canvas_run): one pass of a drawing
// operation as browser/canvas2d.c did it on the CPU (c2d_finish, c2d_composite
// and the rest), its arithmetic theirs: premultiplied floats, the bitmap
// straight RGBA bytes, rounded on the way back.

layout(std430, set = 0, binding = 0) readonly buffer Ops { uint w[]; } ops;    // TgCanOp records, 64 words each
layout(std430, set = 0, binding = 1) readonly buffer Tab { float t[]; } tab;   // segments, stops, filters

layout(set = 1, binding = 0) uniform sampler2D in0;   // the source image (float), a layer, put's or copy's pixels
layout(set = 1, binding = 1) uniform sampler2D in1;   // the paint's image; the destination's copy; a second image
layout(set = 1, binding = 2) uniform sampler2D in2;   // the clip's coverage (alpha)
layout(set = 1, binding = 3) uniform sampler2D in3;   // (spare)

// (a, b: the region x0 y0, x1 y1 packed (16 bits each); c, d: in0's origin, where its pixel
// (0, 0) is in this image's; f0..f3 the mode's own numbers)
layout(push_constant) uniform Push {
    int op, mode, a, b, c, d;
    float f0, f1, f2, f3;
} pc;

layout(location = 0) out vec4 o_color;

const int M_SRC = 0, M_PRE = 1, M_BLUR = 2, M_MATRIX = 3, M_TRANSFER = 4, M_QUANT = 5, M_SHADOW = 6, M_OVER = 7,
          M_COMPOSITE = 8, M_CLEAR = 9, M_CLIP = 10, M_PUT = 11, M_COPY = 12, M_ZERO = 13, M_TWIN = 14, M_SCALE = 15;

int g_base;
uint W(int i) { return ops.w[g_base + i]; }
int I(int i) { return int(ops.w[g_base + i]); }
float F(int i) { return uintBitsToFloat(ops.w[g_base + i]); }
// (TgCanOp's fields by word)
const int O_OP = 0, O_TARGET = 1, O_CLIP = 2, O_FLAGS = 3, O_SEG = 4, O_SEGN = 5, O_GRP = 6, O_GRPN = 7, O_PAINT = 8,
          O_SRC = 9, O_STOP = 10, O_STOPN = 11, O_FILT = 12, O_FILTN = 13, O_BOX = 20, O_COL = 24, O_INV = 28, O_G = 34,
          O_CL = 40, O_ALPHA = 44, O_OPR = 45, O_NOWN = 46, O_SH = 48, O_OX = 55, O_OY = 56, O_DX = 57, O_DY = 58,
          O_SX = 59, O_SY = 60;
const uint F_SMOOTH = 2u, F_REPX = 4u, F_REPY = 8u, F_CLAMP = 16u, F_EVENODD = 32u;

int imod(int a, int n) { return a >= 0 ? a % n : (n - ((-a) % n)) % n; }
float u8(float v) { return clamp(floor(v * 255.0 + 0.5), 0.0, 255.0); }

// ---- coverage: plutovg's (FreeType's gray rasterizer), by area ----
float area_r(float u) { return u <= 0.0 ? u : u >= 1.0 ? 0.5 : u - 0.5 * u * u; }
float winding(int so, int sn, vec2 px) {
    float acc = 0.0;
    for (int i = 0; i < sn; i++) {
        int b = so + i * 4;
        float x0 = tab.t[b], y0 = tab.t[b + 1], x1 = tab.t[b + 2], y1 = tab.t[b + 3];
        if (y0 == y1) continue;
        float dir = 1.0;
        if (y0 > y1) { float tx = x0; x0 = x1; x1 = tx; float ty = y0; y0 = y1; y1 = ty; dir = -1.0; }
        float ya = max(y0, px.y), yb = min(y1, px.y + 1.0);
        if (yb <= ya) continue;
        float k = (x1 - x0) / (y1 - y0);
        float ua = x0 + (ya - y0) * k - px.x, ub = x0 + (yb - y0) * k - px.x;
        float avg = abs(ub - ua) < 1e-4 ? clamp(1.0 - 0.5 * (ua + ub), 0.0, 1.0) : clamp((area_r(ub) - area_r(ua)) / (ub - ua), 0.0, 1.0);
        acc += dir * (yb - ya) * avg;
    }
    return acc;
}
int cov_of(int so, int sn, vec2 px, bool eo) {
    float acc = abs(winding(so, sn, px)), c;
    if (eo) { c = acc - 2.0 * floor(acc * 0.5); if (c > 1.0) c = 2.0 - c; }
    else c = min(acc, 1.0);
    return min(int(c * 256.0 + 1e-3), 255);
}
// (the coverage at a pixel, of 255: the path's, or its glyphs' each over the others)
int coverage(vec2 px) {
    bool eo = (W(O_FLAGS) & F_EVENODD) != 0u;
    int gn = I(O_GRPN);
    if (gn <= 0) return cov_of(I(O_SEG), I(O_SEGN), px, eo);
    int a = 0;
    for (int g = 0; g < gn; g++) {
        int gb = I(O_GRP) + g * 6;
        // (past the glyph's box: it covers nothing there)
        if (px.x >= tab.t[gb + 4] || px.x + 1.0 <= tab.t[gb + 2] || px.y >= tab.t[gb + 5] || px.y + 1.0 <= tab.t[gb + 3]) continue;
        // (a glyph's segments: kept inside the op's own)
        int s0 = I(O_SEG), s1 = s0 + I(O_SEGN) * 4;
        int so = clamp(int(tab.t[gb]), s0, s1);
        int sn = clamp(int(tab.t[gb + 1]), 0, (s1 - so) / 4);
        int c = cov_of(so, sn, px, false);
        a = a + (c * (255 - a) + 127) / 255;   // (over: as a scratch bitmap takes each glyph)
    }
    return a;
}

// ---- paints (canvas2d.c c2d_paint_at) ----
vec4 texel8(sampler2D s, ivec2 q) {   // (a stored straight pixel, premultiplied)
    vec4 c = texelFetch(s, q, 0);
    return vec4(c.rgb * c.a, c.a);
}
vec4 grad_at(float t) {
    int so = I(O_STOP), n = I(O_STOPN);
    vec4 c;
    if (n <= 0) return vec4(0.0);
    if (t <= tab.t[so]) c = vec4(tab.t[so + 1], tab.t[so + 2], tab.t[so + 3], tab.t[so + 4]);
    else if (t >= tab.t[so + (n - 1) * 5]) { int b = so + (n - 1) * 5; c = vec4(tab.t[b + 1], tab.t[b + 2], tab.t[b + 3], tab.t[b + 4]); }
    else {
        int i = 0;
        while (i + 1 < n && tab.t[so + (i + 1) * 5] <= t) i++;
        int a = so + i * 5, b = so + min(i + 1, n - 1) * 5;
        float f = tab.t[b] > tab.t[a] ? (t - tab.t[a]) / (tab.t[b] - tab.t[a]) : 1.0;
        c = vec4(tab.t[a + 1], tab.t[a + 2], tab.t[a + 3], tab.t[a + 4]) +
            (vec4(tab.t[b + 1], tab.t[b + 2], tab.t[b + 3], tab.t[b + 4]) - vec4(tab.t[a + 1], tab.t[a + 2], tab.t[a + 3], tab.t[a + 4])) * f;
    }
    return vec4(c.rgb / 255.0 * c.a, c.a);
}
vec4 img_sample(float u, float v) {
    ivec2 ts = textureSize(in1, 0);
    int iw = ts.x, ih = ts.y;
    uint fl = W(O_FLAGS);
    bool rx = (fl & F_REPX) != 0u, ry = (fl & F_REPY) != 0u, cl = (fl & F_CLAMP) != 0u;
    if ((fl & F_SMOOTH) == 0u) {
        int x = int(floor(u)), y = int(floor(v));
        if (cl) {
            int cx0 = int(floor(F(O_CL))), cy0 = int(floor(F(O_CL + 1))), cx1 = int(ceil(F(O_CL) + F(O_CL + 2))) - 1, cy1 = int(ceil(F(O_CL + 1) + F(O_CL + 3))) - 1;
            x = clamp(x, cx0, max(cx0, cx1)); y = clamp(y, cy0, max(cy0, cy1));
        }
        if (rx) x = imod(x, iw);
        if (ry) y = imod(y, ih);
        if (x < 0 || y < 0 || x >= iw || y >= ih) return vec4(0.0);
        return texel8(in1, ivec2(x, y));
    }
    float fx = u - 0.5, fy = v - 0.5;
    if (cl) {
        float lo = F(O_CL), hi = max(F(O_CL) + F(O_CL + 2) - 1.0, lo);
        fx = clamp(fx, lo, hi);
        lo = F(O_CL + 1); hi = max(F(O_CL + 1) + F(O_CL + 3) - 1.0, lo);
        fy = clamp(fy, lo, hi);
    }
    int x0 = int(floor(fx)), y0 = int(floor(fy));
    float ax = fx - float(x0), ay = fy - float(y0);
    vec4 c[4];
    for (int k = 0; k < 4; k++) {
        int x = x0 + (k & 1), y = y0 + (k >> 1);
        if (cl) { x = clamp(x, 0, iw - 1); y = clamp(y, 0, ih - 1); }
        if (rx) x = imod(x, iw);
        if (ry) y = imod(y, ih);
        c[k] = (x < 0 || y < 0 || x >= iw || y >= ih) ? vec4(0.0) : texel8(in1, ivec2(x, y));
    }
    vec4 t = c[0] + (c[1] - c[0]) * ax, b = c[2] + (c[3] - c[2]) * ax;
    return t + (b - t) * ay;
}
vec4 paint_at(ivec2 p) {
    uint kind = W(O_PAINT);
    if (kind == 0u) return vec4(F(O_COL), F(O_COL + 1), F(O_COL + 2), F(O_COL + 3));
    if (kind >= 5u) return vec4(0.0);
    float dx = float(p.x) + 0.5 - F(O_OX), dy = float(p.y) + 0.5 - F(O_OY);
    float u = F(O_INV) * dx + F(O_INV + 2) * dy + F(O_INV + 4), v = F(O_INV + 1) * dx + F(O_INV + 3) * dy + F(O_INV + 5);
    if (kind == 4u) return img_sample(u, v);
    float t = 0.0;
    if (kind == 1u) {
        float gx = F(O_G + 2) - F(O_G), gy = F(O_G + 3) - F(O_G + 1), l2 = gx * gx + gy * gy;
        t = ((u - F(O_G)) * gx + (v - F(O_G + 1)) * gy) / l2;
    } else if (kind == 2u) {
        float x0 = F(O_G), y0 = F(O_G + 1), r0 = F(O_G + 2), x1 = F(O_G + 3), y1 = F(O_G + 4), r1 = F(O_G + 5);
        float cdx = x1 - x0, cdy = y1 - y0, dr = r1 - r0, pdx = u - x0, pdy = v - y0;
        float A = cdx * cdx + cdy * cdy - dr * dr, B = pdx * cdx + pdy * cdy + r0 * dr, C = pdx * pdx + pdy * pdy - r0 * r0;
        bool have = false;
        float w = 0.0;
        if (abs(A) < 1e-9) {
            if (abs(B) > 1e-12) { w = C / (2.0 * B); have = r0 + w * dr >= 0.0; }
        } else {
            float disc = B * B - A * C;
            if (disc >= 0.0) {
                float sq = sqrt(disc), w1 = (B + sq) / A, w2 = (B - sq) / A;
                if (w1 < w2) { float tt = w1; w1 = w2; w2 = tt; }
                if (r0 + w1 * dr >= 0.0) { w = w1; have = true; }
                else if (r0 + w2 * dr >= 0.0) { w = w2; have = true; }
            }
        }
        if (!have) return vec4(0.0);
        t = w;
    } else {
        float ang = atan(v - F(O_G + 2), u - F(O_G + 1)) - F(O_G);
        t = ang / 6.283185307179586;
        t -= floor(t);
    }
    if (!(t > 0.0)) t = 0.0;
    if (t > 1.0) t = 1.0;
    return grad_at(t);
}

// ---- compositing (c2d_comp) ----
float blend1(int op, float b, float s) {
    if (op == 11) return b * s;
    if (op == 12) return b + s - b * s;
    if (op == 13) return b <= 0.5 ? 2.0 * b * s : 1.0 - 2.0 * (1.0 - b) * (1.0 - s);
    if (op == 14) return min(b, s);
    if (op == 15) return max(b, s);
    if (op == 16) return b == 0.0 ? 0.0 : s >= 1.0 ? 1.0 : min(1.0, b / (1.0 - s));
    if (op == 17) return b >= 1.0 ? 1.0 : s <= 0.0 ? 0.0 : 1.0 - min(1.0, (1.0 - b) / s);
    if (op == 18) return s <= 0.5 ? b * 2.0 * s : b + (2.0 * s - 1.0) - b * (2.0 * s - 1.0);
    if (op == 19) {
        if (s <= 0.5) return b - (1.0 - 2.0 * s) * b * (1.0 - b);
        float d = b <= 0.25 ? ((16.0 * b - 12.0) * b + 4.0) * b : sqrt(b);
        return b + (2.0 * s - 1.0) * (d - b);
    }
    if (op == 20) return abs(b - s);
    if (op == 21) return b + s - 2.0 * b * s;
    return s;
}
float lumf(vec3 c) { return 0.3 * c.r + 0.59 * c.g + 0.11 * c.b; }
vec3 clipcolor(vec3 c) {
    float l = lumf(c), n = min(c.r, min(c.g, c.b)), x = max(c.r, max(c.g, c.b));
    for (int i = 0; i < 3; i++) {
        if (n < 0.0) c[i] = l + (c[i] - l) * l / (l - n);
        if (x > 1.0) c[i] = l + (c[i] - l) * (1.0 - l) / (x - l);
    }
    return c;
}
vec3 setlum(vec3 c, float l) { return clipcolor(c + (l - lumf(c))); }
float satf(vec3 c) { return max(c.r, max(c.g, c.b)) - min(c.r, min(c.g, c.b)); }
vec3 setsat(vec3 c, float s) {
    int mx = 0, mn = 0;
    for (int i = 1; i < 3; i++) { if (c[i] > c[mx]) mx = i; if (c[i] < c[mn]) mn = i; }
    if (mx == mn) return vec3(0.0);
    int md = 3 - mx - mn;
    vec3 o = c;
    if (c[mx] > c[mn]) { o[md] = (c[md] - c[mn]) * s / (c[mx] - c[mn]); o[mx] = s; }
    else { o[md] = 0.0; o[mx] = 0.0; }
    o[mn] = 0.0;
    return o;
}
vec4 comp(int op, vec4 s, vec4 d) {
    float as_ = s.a, ab = d.a, fa, fb;
    if (op == 0) { fa = 1.0; fb = 1.0 - as_; }
    else if (op == 1) { fa = ab; fb = 0.0; }
    else if (op == 2) { fa = 1.0 - ab; fb = 0.0; }
    else if (op == 3) { fa = ab; fb = 1.0 - as_; }
    else if (op == 4) { fa = 1.0 - ab; fb = 1.0; }
    else if (op == 5) { fa = 0.0; fb = as_; }
    else if (op == 6) { fa = 0.0; fb = 1.0 - as_; }
    else if (op == 7) { fa = 1.0 - ab; fb = as_; }
    else if (op == 8) { fa = 1.0; fb = 1.0; }
    else if (op == 9) { fa = 1.0; fb = 0.0; }
    else if (op == 10) { fa = 1.0 - ab; fb = 1.0 - as_; }
    else {
        vec3 cs = as_ > 0.0 ? s.rgb / as_ : vec3(0.0), cb = ab > 0.0 ? d.rgb / ab : vec3(0.0), r;
        if (op >= 22) {
            if (op == 22) r = setlum(setsat(cs, satf(cb)), lumf(cb));
            else if (op == 23) r = setlum(setsat(cb, satf(cs)), lumf(cb));
            else if (op == 24) r = setlum(cs, lumf(cb));
            else r = setlum(cb, lumf(cs));
        } else r = vec3(blend1(op, cb.r, cs.r), blend1(op, cb.g, cs.g), blend1(op, cb.b, cs.b));
        return vec4(s.rgb * (1.0 - ab) + d.rgb * (1.0 - as_) + as_ * ab * r, as_ + ab * (1.0 - as_));
    }
    return clamp(s * fa + d * fb, 0.0, 1.0);
}
// (c2d_store: straight bytes, rounded; an opaque canvas's: its colors premultiplied over black, alpha 255)
vec4 store(vec4 r, bool opaque) {
    if (opaque) return vec4(u8(r.r), u8(r.g), u8(r.b), 255.0) / 255.0;
    float a = clamp(r.a, 0.0, 1.0), A = u8(a);
    if (A == 0.0) return vec4(0.0);
    return vec4(u8(r.r / a), u8(r.g / a), u8(r.b / a), A) / 255.0;
}

bool in_box(ivec2 p) { return p.x >= I(O_BOX) && p.y >= I(O_BOX + 1) && p.x < I(O_BOX + 2) && p.y < I(O_BOX + 3); }

void main() {
    g_base = pc.op * 64;
    ivec2 p = ivec2(gl_FragCoord.xy);
    int mode = pc.mode;
    if (mode == M_ZERO) { o_color = vec4(0.0); return; }
    if (mode == M_SRC) {
        // (the source over the box: coverage in the paint, times the global alpha)
        if (!in_box(p)) { o_color = vec4(0.0); return; }
        int cv = coverage(vec2(p));
        if (cv <= 0) { o_color = vec4(0.0); return; }
        float ga = clamp(F(O_ALPHA), 0.0, 1.0);
        o_color = paint_at(p) * (float(cv) / 255.0) * ga;
        return;
    }
    if (mode == M_PRE) {
        // (a layer's pixels, premultiplied, times its alpha when that comes first (pc.f0, 1 none))
        vec4 c = texel8(in0, p);
        o_color = c * pc.f0;
        return;
    }
    if (mode == M_TWIN) {
        // (the twin, the shadow's source moved: the shadow under what was drawn (pc.f0 its alpha; col from the filter))
        int fb = pc.c;   // (the color's alpha, in the table)
        vec4 col = vec4(pc.f1, pc.f2, pc.f3, 0.0);
        col.a = tab.t[fb];
        col.rgb = col.rgb / 255.0 * col.a;
        vec4 tw = texel8(in1, p), big = texelFetch(in0, p, 0);
        float a = tw.a * pc.f0;
        o_color = big + col * a * (1.0 - big.a);
        return;
    }
    // (filters and shadows over the float image in0, inside its region (pc.a: x0 y0, pc.b: x1 y1 packed))
    ivec2 r0 = ivec2(pc.a & 0xffff, pc.a >> 16), r1 = ivec2(pc.b & 0xffff, pc.b >> 16);
    bool inr = p.x >= r0.x && p.y >= r0.y && p.x < r1.x && p.y < r1.y;
    ivec2 org = ivec2(pc.c, pc.d);
    if (mode == M_SCALE) {
        // (in0 where it is (its origin), times pc.f0; transparent past it and past the region)
        ivec2 q = p - org;
        ivec2 sz = textureSize(in0, 0);
        o_color = (!inr || q.x < 0 || q.y < 0 || q.x >= sz.x || q.y >= sz.y) ? vec4(0.0) : texelFetch(in0, q, 0) * pc.f0;
        return;
    }
    if (mode == M_BLUR) {
        // (c2d_blur's gaussian along one axis: pc.f0 the deviation, pc.f1 0 across, 1 down; transparent past the region)
        if (!inr) { o_color = vec4(0.0); return; }
        float sg = pc.f0;
        if (!(sg > 0.0)) { o_color = texelFetch(in0, p, 0); return; }
        int r = min(int(ceil(sg * 3.0)), 512);
        bool down = pc.f1 > 0.5;
        float sum = 0.0;
        for (int i = -r; i <= r; i++) sum += exp(-0.5 * float(i * i) / (sg * sg));
        int at = down ? p.y : p.x, lo = down ? r0.y : r0.x, hi = down ? r1.y : r1.x;
        int k0 = max(at - r, lo), k1 = min(at + r, hi - 1);
        vec4 c = vec4(0.0);
        for (int k = k0; k <= k1; k++) {
            float wt = pc.f3 > 0.5 ? tab.t[int(pc.f2) + (k - at + r)] : exp(-0.5 * float((k - at) * (k - at)) / (sg * sg)) / sum;
            c += wt * texelFetch(in0, down ? ivec2(p.x, k) : ivec2(k, p.y), 0);
        }
        o_color = c;
        return;
    }
    if (mode == M_MATRIX) {
        // (a color matrix, its 20 values in the table at pc.f0)
        vec4 px = texelFetch(in0, p, 0);
        if (!inr) { o_color = vec4(0.0); return; }
        int m = int(pc.f0);
        float a = px.a;
        vec4 c = vec4(a <= 0.0 ? vec3(0.0) : px.rgb / a, a), o;
        for (int rr = 0; rr < 4; rr++)
            o[rr] = clamp(tab.t[m + rr * 5] * c.r + tab.t[m + rr * 5 + 1] * c.g + tab.t[m + rr * 5 + 2] * c.b + tab.t[m + rr * 5 + 3] * c.a + tab.t[m + rr * 5 + 4], 0.0, 1.0);
        o_color = vec4(o.rgb * o.a, o.a);
        return;
    }
    if (mode == M_TRANSFER) {
        // (component transfer: per channel (type, n, values...) from the table at pc.f0)
        vec4 px = texelFetch(in0, p, 0);
        if (!inr) { o_color = vec4(0.0); return; }
        float a = px.a;
        vec4 cc = vec4(a > 0.0 ? px.rgb / a : vec3(0.0), a);
        int at = int(pc.f0), end = at + int(pc.f1);
        for (int ch = 0; ch < 4 && at + 2 <= end; ch++) {
            int ft = int(tab.t[at]), n = int(tab.t[at + 1]), v = at + 2;
            at += 2 + n;
            if (at > end) break;
            float C = cc[ch], o = C;
            if (ft == 1 && n >= 1) {
                if (n == 1) o = tab.t[v];
                else { int kk = C >= 1.0 ? n - 2 : int(floor(C * float(n - 1))); kk = max(kk, 0); o = tab.t[v + kk] + (C - float(kk) / float(n - 1)) * float(n - 1) * (tab.t[v + kk + 1] - tab.t[v + kk]); }
            } else if (ft == 2 && n >= 1) { int kk = C >= 1.0 ? n - 1 : int(floor(C * float(n))); kk = max(kk, 0); o = tab.t[v + kk]; }
            else if (ft == 3 && n >= 2) o = tab.t[v] * C + tab.t[v + 1];
            else if (ft == 4 && n >= 3) o = tab.t[v] * pow(C, tab.t[v + 1]) + tab.t[v + 2];
            cc[ch] = clamp(o, 0.0, 1.0);
        }
        o_color = vec4(cc.rgb * cc.a, cc.a);
        return;
    }
    if (mode == M_QUANT) {
        // (c2d_svg_quant: through straight bytes, premultiplied bytes (pc.f0 1: truncating), straight again)
        vec4 px = texelFetch(in0, p, 0);
        if (!inr) { o_color = vec4(0.0); return; }
        float a = clamp(px.a, 0.0, 1.0), A = floor(a * 255.0 + 0.5);
        if (A <= 0.0) { o_color = vec4(0.0); return; }
        vec4 o;
        for (int k = 0; k < 3; k++) {
            float c = a > 0.0 ? clamp(px[k] / a, 0.0, 1.0) : 0.0;
            float C = floor(c * 255.0 + 0.5);
            int Ci = int(C), Ai = int(A);
            int Pi = pc.f0 > 0.5 ? (Ci * Ai) / 255 : (Ci * Ai + 127) / 255;
            float P = float(Pi);
            float C2 = Ai == 255 ? P : float((Pi * 255 + Ai / 2) / Ai);
            C2 = min(C2, 255.0);
            o[k] = C2 / 255.0 * (A / 255.0);
        }
        o.a = A / 255.0;
        o_color = o;
        return;
    }
    if (mode == M_SHADOW) {
        // (a shadow: in0's alpha (where its origin puts it) moved by (pc.f0, pc.f1), in the color (the op's
        // shadow, or a filter's from the table at pc.f2))
        if (!inr) { o_color = vec4(0.0); return; }
        ivec2 q = p - org - ivec2(int(pc.f0), int(pc.f1));
        ivec2 sz = textureSize(in0, 0);
        float a = (q.x < 0 || q.y < 0 || q.x >= sz.x || q.y >= sz.y) ? 0.0 : texelFetch(in0, q, 0).a;
        vec4 col;
        if (pc.f2 < 0.0) col = vec4(F(O_SH) / 255.0 * F(O_SH + 3), F(O_SH + 1) / 255.0 * F(O_SH + 3), F(O_SH + 2) / 255.0 * F(O_SH + 3), F(O_SH + 3));
        else { int c = int(pc.f2); col = vec4(tab.t[c] / 255.0 * tab.t[c + 3], tab.t[c + 1] / 255.0 * tab.t[c + 3], tab.t[c + 2] / 255.0 * tab.t[c + 3], tab.t[c + 3]); }
        o_color = col * a;
        return;
    }
    if (mode == M_OVER) {
        // (in0 over in1's: a drop shadow's image under the filtered one)
        if (!inr) { o_color = vec4(0.0); return; }
        vec4 a = texelFetch(in0, p, 0), s = texelFetch(in1, p, 0);
        o_color = a + s * (1.0 - a.a);
        return;
    }
    if (mode == M_COMPOSITE) {
        // (in0 (zero past the source's region r0..r1) by the operator onto in1 (the target as it was), in the clip in2 (pc.f1 1: one))
        ivec2 sz0 = textureSize(in0, 0), q0 = p - org;
        vec4 d = texel8(in1, p), s = inr && q0.x >= 0 && q0.y >= 0 && q0.x < sz0.x && q0.y < sz0.y ? texelFetch(in0, q0, 0) : vec4(0.0);
        float cl = pc.f1 > 0.5 ? texelFetch(in2, p, 0).a : 1.0;
        cl = floor(cl * 255.0 + 0.5) / 255.0;
        if (cl <= 0.0) { o_color = texelFetch(in1, p, 0); return; }
        vec4 o = comp(int(pc.f0), s, d), r = d + (o - d) * cl;
        o_color = store(r, pc.f2 > 0.5);
        return;
    }
    if (mode == M_CLEAR) {
        // (the coverage, in the clip, cleared: straight colors kept, their alpha less)
        vec4 q = texelFetch(in1, p, 0) * 255.0;
        q = floor(q + 0.5);
        if (!in_box(p)) { o_color = q / 255.0; return; }
        float cl = pc.f1 > 0.5 ? floor(texelFetch(in2, p, 0).a * 255.0 + 0.5) / 255.0 : 1.0;
        float cv = float(coverage(vec2(p))) / 255.0 * cl;
        if (cv <= 0.0) { o_color = q / 255.0; return; }
        if (pc.f2 > 0.5) { o_color = vec4(u8(q.r / 255.0 * (1.0 - cv)), u8(q.g / 255.0 * (1.0 - cv)), u8(q.b / 255.0 * (1.0 - cv)), q.a) / 255.0; return; }
        float A = u8(q.a / 255.0 * (1.0 - cv));
        o_color = A == 0.0 ? vec4(0.0) : vec4(q.rgb, A) / 255.0;
        return;
    }
    if (mode == M_CLIP) {
        // (clip_with: the clip's coverage times the path's, rounded (c * cv + 127) / 255)
        float c = pc.f1 > 0.5 ? floor(texelFetch(in2, p, 0).a * 255.0 + 0.5) : 255.0;
        float cv = in_box(p) && pc.f0 > 0.5 ? float(coverage(vec2(p))) : 0.0;
        float o = float((int(c) * int(cv) + 127) / 255);
        o_color = vec4(o / 255.0);
        return;
    }
    if (mode == M_PUT) {
        // (ImageData's pixels as they are, from in0 at (p - (dx, dy)), its part x0 y0 x1 y1)
        ivec2 q = p - ivec2(int(F(O_DX)), int(F(O_DY)));
        vec4 cur = texelFetch(in1, p, 0);
        if (q.x < I(O_BOX) || q.y < I(O_BOX + 1) || q.x >= I(O_BOX + 2) || q.y >= I(O_BOX + 3)) { o_color = cur; return; }
        ivec2 sz = textureSize(in0, 0);
        if (q.x < 0 || q.y < 0 || q.x >= sz.x || q.y >= sz.y) { o_color = cur; return; }
        vec4 c = floor(texelFetch(in0, q, 0) * 255.0 + 0.5) / 255.0;
        if (c.a == 0.0) c.rgb = vec3(0.0);
        if (pc.f2 > 0.5) c.a = 1.0;
        o_color = c;
        return;
    }
    if (mode == M_COPY) {
        // (src's part at (sx, sy) copied: straight, a transparent pixel black)
        ivec2 q = p + ivec2(int(F(O_SX)), int(F(O_SY)));
        ivec2 sz = textureSize(in0, 0);
        if (q.x < 0 || q.y < 0 || q.x >= sz.x || q.y >= sz.y) { o_color = vec4(0.0); return; }
        vec4 c = floor(texelFetch(in0, q, 0) * 255.0 + 0.5) / 255.0;
        o_color = c.a == 0.0 ? vec4(0.0) : c;
        return;
    }
    o_color = vec4(0.0);
}
