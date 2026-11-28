#version 450
// A filter op (TG_IMAGE_FX, gpu_vk.c vk_texture_fx): one pixel of its result,
// premultiplied, in the op's color space (sRGB or linearRGB).  The ops'
// arithmetic is svg_filter.c's, which the CPU ran before.

layout(std430, set = 0, binding = 0) readonly buffer Ops { uint w[]; } ops;    // TgFxOp records, 64 words each
layout(std430, set = 0, binding = 1) readonly buffer Tab { float t[]; } tab;   // the program's table

layout(set = 1, binding = 0) uniform sampler2D in1;
layout(set = 1, binding = 1) uniform sampler2D in2;

// (kind: 0 an op's result (premultiplied, space s), 1 an image the GPU drew
// (premultiplied, sRGB), 2 an uploaded image (straight, sRGB), 3 none;
// alpha: its alpha alone; pass: a two-pass op's second)
layout(push_constant) uniform Push {
    int op, pass;
    int k1, k2;
    int s1, s2;
    int a1, a2;
} pc;

layout(location = 0) out vec4 o_color;

const int COPY = 0, FLOOD = 1, OFFSET = 2, BLUR = 3, MATRIX = 4, TRANSFER = 5, BLEND = 6, COMPOSITE = 7, OVER = 8,
          MORPH = 9, TILE = 10, DISPLACE = 11, CONVOLVE = 12, TURBULENCE = 13, LIGHTING = 14, IMAGE = 15, GRADIENT = 16;

int g_base;
int imod(int a, int n) { return a >= 0 ? a % n : (n - ((-a) % n)) % n; }
int g_lin;
float P(int i) { return uintBitsToFloat(ops.w[g_base + 12 + i]); }
int OPW(int i) { return int(ops.w[g_base + i]); }

float s2l(float c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
float l2s(float c) { return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055; }

// (premultiplied c from space `from` to the op's)
vec4 to_space(vec4 c, int from) {
    if (from == g_lin || c.a <= 0.0) return c;
    vec3 u = clamp(c.rgb / c.a, 0.0, 1.0);
    if (g_lin == 1) u = vec3(s2l(u.r), s2l(u.g), s2l(u.b));
    else u = vec3(l2s(u.r), l2s(u.g), l2s(u.b));
    return vec4(u * c.a, c.a);
}

// An input's pixel q, premultiplied, in the op's space; transparent past its edges.
vec4 inp(int which, ivec2 q) {
    int kind = which == 1 ? pc.k1 : pc.k2;
    if (kind == 3) return vec4(0.0);
    ivec2 sz = which == 1 ? textureSize(in1, 0) : textureSize(in2, 0);
    if (q.x < 0 || q.y < 0 || q.x >= sz.x || q.y >= sz.y) return vec4(0.0);
    vec4 c = which == 1 ? texelFetch(in1, q, 0) : texelFetch(in2, q, 0);
    if (kind == 2) c = vec4(c.rgb * c.a, c.a);
    if ((which == 1 ? pc.a1 : pc.a2) != 0) c = vec4(0.0, 0.0, 0.0, c.a);
    return to_space(c, kind == 0 ? (which == 1 ? pc.s1 : pc.s2) : 0);
}

vec4 unpre(vec4 c) { return c.a > 0.0 ? vec4(clamp(c.rgb / c.a, 0.0, 1.0), c.a) : vec4(0.0); }

// ---- blending (svg_filter.c blend1, blend_px) ----
float blend1(int m, float b, float s) {
    if (m == 1) return b * s;
    if (m == 2) return b + s - b * s;
    if (m == 3) return b <= 0.5 ? 2.0 * b * s : 1.0 - 2.0 * (1.0 - b) * (1.0 - s);
    if (m == 4) return min(b, s);
    if (m == 5) return max(b, s);
    if (m == 6) return b <= 0.0 ? 0.0 : s >= 1.0 ? 1.0 : min(1.0, b / (1.0 - s));
    if (m == 7) return b >= 1.0 ? 1.0 : s <= 0.0 ? 0.0 : 1.0 - min(1.0, (1.0 - b) / s);
    if (m == 8) return s <= 0.5 ? 2.0 * b * s : 1.0 - 2.0 * (1.0 - b) * (1.0 - s);
    if (m == 9) {
        if (s <= 0.5) return b - (1.0 - 2.0 * s) * b * (1.0 - b);
        float d = b <= 0.25 ? ((16.0 * b - 12.0) * b + 4.0) * b : sqrt(b);
        return b + (2.0 * s - 1.0) * (d - b);
    }
    if (m == 10) return abs(b - s);
    if (m == 11) return b + s - 2.0 * b * s;
    return s;
}
float lum3(vec3 c) { return 0.3 * c.r + 0.59 * c.g + 0.11 * c.b; }
float sat3(vec3 c) { return max(max(c.r, c.g), c.b) - min(min(c.r, c.g), c.b); }
vec3 clipc(vec3 c) {
    float l = lum3(c), n = min(min(c.r, c.g), c.b), x = max(max(c.r, c.g), c.b);
    if (n < 0.0) c = l + (c - l) * l / (l - n);
    if (x > 1.0) c = l + (c - l) * (1.0 - l) / (x - l);
    return c;
}
vec3 setlum(vec3 c, float l) { return clipc(c + (l - lum3(c))); }
vec3 setsat(vec3 c, float s) {
    float mx = max(max(c.r, c.g), c.b), mn = min(min(c.r, c.g), c.b);
    return mx > mn ? (c - mn) * s / (mx - mn) : vec3(0.0);
}
vec3 blend_px(int m, vec3 cb, vec3 cs) {
    if (m == 12) return setlum(setsat(cs, sat3(cb)), lum3(cb));
    if (m == 13) return setlum(setsat(cb, sat3(cs)), lum3(cb));
    if (m == 14) return setlum(cs, lum3(cb));
    if (m == 15) return setlum(cb, lum3(cs));
    return vec3(blend1(m, cb.r, cs.r), blend1(m, cb.g, cs.g), blend1(m, cb.b, cs.b));
}

// ---- turbulence (svg_filter.c t_noise2, t_turb: the specification's code) ----
const int BSIZE = 256, BM = 255;
const float PERLIN_N = 4096.0;
int g_toff;
int lat(int i) { return int(tab.t[g_toff + i]); }
vec2 grad(int ch, int i) { int b = g_toff + 514 + (ch * 514 + i) * 2; return vec2(tab.t[b], tab.t[b + 1]); }
float noise2(int ch, float x, float y, bool st, int sw, int sh, int wrapx, int wrapy) {
    float t = x + PERLIN_N;
    int bx0 = int(t), bx1 = bx0 + 1;
    float rx0 = t - float(int(t)), rx1 = rx0 - 1.0;
    t = y + PERLIN_N;
    int by0 = int(t), by1 = by0 + 1;
    float ry0 = t - float(int(t)), ry1 = ry0 - 1.0;
    if (st) {
        if (bx0 >= wrapx) bx0 -= sw;
        if (bx1 >= wrapx) bx1 -= sw;
        if (by0 >= wrapy) by0 -= sh;
        if (by1 >= wrapy) by1 -= sh;
    }
    bx0 &= BM; bx1 &= BM; by0 &= BM; by1 &= BM;
    int i = lat(bx0), j = lat(bx1);
    int b00 = lat(i + by0), b10 = lat(j + by0), b01 = lat(i + by1), b11 = lat(j + by1);
    float sx = rx0 * rx0 * (3.0 - 2.0 * rx0), sy = ry0 * ry0 * (3.0 - 2.0 * ry0);
    vec2 q;
    q = grad(ch, b00); float u = rx0 * q.x + ry0 * q.y;
    q = grad(ch, b10); float v = rx1 * q.x + ry0 * q.y;
    float a = mix(u, v, sx);
    q = grad(ch, b01); u = rx0 * q.x + ry1 * q.y;
    q = grad(ch, b11); v = rx1 * q.x + ry1 * q.y;
    float b = mix(u, v, sx);
    return mix(a, b, sy);
}
float turb(int ch, float px, float py, float fx, float fy, int oct, bool fractal, bool stitch, float tx, float ty, float tw, float th) {
    int sw = 0, sh = 0, wrapx = 0, wrapy = 0;
    if (stitch) {
        if (fx != 0.0) { float lo = floor(tw * fx) / tw, hi = ceil(tw * fx) / tw; fx = fx / lo < hi / fx ? lo : hi; }
        if (fy != 0.0) { float lo = floor(th * fy) / th, hi = ceil(th * fy) / th; fy = fy / lo < hi / fy ? lo : hi; }
        sw = int(tw * fx + 0.5); wrapx = int(tx * fx + PERLIN_N + float(sw));
        sh = int(th * fy + 0.5); wrapy = int(ty * fy + PERLIN_N + float(sh));
    }
    float sum = 0.0, vx = px * fx, vy = py * fy, ratio = 1.0;
    for (int k = 0; k < oct && k < 24; k++) {
        float n = noise2(ch, vx, vy, stitch, sw, sh, wrapx, wrapy);
        sum += (fractal ? n : abs(n)) / ratio;
        vx *= 2.0; vy *= 2.0; ratio *= 2.0;
        if (stitch) { sw *= 2; wrapx = 2 * wrapx - int(PERLIN_N); sh *= 2; wrapy = 2 * wrapy - int(PERLIN_N); }
    }
    return sum;
}

void main() {
    g_base = pc.op * 64;
    g_lin = OPW(3);
    int op = OPW(0);
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec2 c = vec2(p) + 0.5;
    // (past its subregion, the filter's region: transparent; a two-pass op's first pass draws all)
    float s0 = uintBitsToFloat(ops.w[g_base + 8]), s1 = uintBitsToFloat(ops.w[g_base + 9]);
    float s2 = uintBitsToFloat(ops.w[g_base + 10]), s3 = uintBitsToFloat(ops.w[g_base + 11]);
    bool two = op == BLUR || op == MORPH;
    if ((!two || pc.pass == 1) && (c.x < s0 || c.x >= s2 || c.y < s1 || c.y >= s3)) { o_color = vec4(0.0); return; }
    vec4 r = vec4(0.0);
    if (op == COPY) {
        r = inp(1, p);
        // (the image's last op, p0 1: its colors unpremultiplied, rounded as grad_raster's are)
        if (P(0) >= 0.5) {
            // (rounded here, to the nearest of 255ths: the store into 8 bits need not round to nearest)
            vec3 u = r.a > 0.0 ? min(r.rgb / r.a * 255.0 + (P(1) >= 0.5 ? 0.01 : 0.0), 255.0) : vec3(0.0);
            o_color = vec4(floor(u + 0.5), floor(clamp(r.a, 0.0, 1.0) * 255.0 + 0.5)) / 255.0;
            return;
        }
    } else if (op == FLOOD) {
        r = vec4(P(0), P(1), P(2), P(3));
    } else if (op == OFFSET) {
        r = inp(1, p - ivec2(int(P(0)), int(P(1))));
    } else if (op == BLUR) {
        float sigma = pc.pass == 0 ? P(0) : P(1);
        if (sigma <= 0.0) r = inp(1, p);
        else {
            int rad = min(int(ceil(sigma * 3.0)), 512);
            ivec2 sz = textureSize(in1, 0);
            int at = pc.pass == 0 ? p.x : p.y, n = pc.pass == 0 ? sz.x : sz.y;
            float sum = 0.0;
            for (int i = -rad; i <= rad; i++) sum += exp(-0.5 * float(i * i) / (sigma * sigma));
            int k0 = max(at - rad, 0), k1 = min(at + rad, n - 1);
            for (int k = k0; k <= k1; k++) {
                float wgt = exp(-0.5 * float((k - at) * (k - at)) / (sigma * sigma)) / sum;
                r += wgt * inp(1, pc.pass == 0 ? ivec2(k, p.y) : ivec2(p.x, k));
            }
        }
    } else if (op == MATRIX) {
        vec4 s = inp(1, p);
        vec4 u = s.a > 0.0 ? vec4(clamp(s.rgb / s.a, 0.0, 1.0), s.a) : vec4(0.0);
        vec4 q;
        for (int row = 0; row < 4; row++)
            q[row] = clamp(P(row * 5) * u.r + P(row * 5 + 1) * u.g + P(row * 5 + 2) * u.b + P(row * 5 + 3) * u.a + P(row * 5 + 4), 0.0, 1.0);
        r = vec4(q.rgb * q.a, q.a);
    } else if (op == TRANSFER) {
        int to = OPW(4);
        vec4 s = inp(1, p);
        float a = s.a;
        vec3 u = a > 0.0 ? clamp(s.rgb / a, 0.0, 1.0) : vec3(0.0);
        float na = tab.t[to + 3 * 1024 + int(a * 1023.0 + 0.5)];
        r = vec4(tab.t[to + int(u.r * 1023.0 + 0.5)] * na, tab.t[to + 1024 + int(u.g * 1023.0 + 0.5)] * na,
                 tab.t[to + 2048 + int(u.b * 1023.0 + 0.5)] * na, na);
    } else if (op == BLEND) {
        vec4 s = inp(1, p), t = inp(2, p);
        int mode = int(P(0));
        float as_ = s.a, ab = t.a;
        vec3 cs = as_ > 0.0 ? s.rgb / as_ : vec3(0.0), cb = ab > 0.0 ? t.rgb / ab : vec3(0.0);
        vec3 mx = blend_px(mode, cb, cs);
        r.rgb = clamp((1.0 - ab) * s.rgb + (1.0 - as_) * t.rgb + as_ * ab * (mode == 0 ? cs : mx), 0.0, 1.0);
        r.a = as_ + ab - as_ * ab;
    } else if (op == COMPOSITE) {
        vec4 s = inp(1, p), t = inp(2, p);
        int o = int(P(0));
        if (o == 6) {
            float oa = clamp(P(1) * s.a * t.a + P(2) * s.a + P(3) * t.a + P(4), 0.0, 1.0);
            vec3 v = clamp(P(1) * s.rgb * t.rgb + P(2) * s.rgb + P(3) * t.rgb + P(4), 0.0, 1.0);
            r = vec4(min(v, vec3(oa)), oa);
        } else {
            float fa = 1.0, fb = 1.0 - s.a;
            if (o == 1) { fa = t.a; fb = 0.0; }
            else if (o == 2) { fa = 1.0 - t.a; fb = 0.0; }
            else if (o == 3) { fa = t.a; fb = 1.0 - s.a; }
            else if (o == 4) { fa = 1.0 - t.a; fb = 1.0 - s.a; }
            else if (o == 5) { fa = 1.0; fb = 1.0; }
            r = clamp(s * fa + t * fb, 0.0, 1.0);
        }
    } else if (op == OVER) {
        vec4 s = inp(1, p), t = inp(2, p);
        r = s + t * (1.0 - s.a);
    } else if (op == MORPH) {
        int rad = pc.pass == 0 ? int(P(0)) : int(P(1));
        bool dil = P(2) >= 0.5;
        vec4 v = dil ? vec4(0.0) : vec4(1.0);
        for (int q = -rad; q <= rad; q++) {
            vec4 s = inp(1, pc.pass == 0 ? ivec2(p.x + q, p.y) : ivec2(p.x, p.y + q));
            v = dil ? max(v, s) : min(v, s);
        }
        r = v;
    } else if (op == TILE) {
        float tx0 = P(0), ty0 = P(1), tw = P(2), th = P(3);
        if (tw >= 1.0 && th >= 1.0) {
            float px = float(p.x) - tx0, py = float(p.y) - ty0;
            px -= floor(px / tw) * tw;
            py -= floor(py / th) * th;
            r = inp(1, ivec2(int(tx0 + px), int(ty0 + py)));
        }
    } else if (op == DISPLACE) {
        vec4 m = inp(2, p);
        int xc = int(P(2)), yc = int(P(3));
        float mx = xc == 3 ? m.a : m.a > 0.0 ? m[xc] / m.a : 0.0, my = yc == 3 ? m.a : m.a > 0.0 ? m[yc] / m.a : 0.0;
        r = inp(1, ivec2(int(floor(float(p.x) + P(0) * (mx - 0.5) + 0.5)), int(floor(float(p.y) + P(1) * (my - 0.5) + 0.5))));
    } else if (op == CONVOLVE) {
        int ow = int(P(0)), oh = int(P(1)), tx = int(P(2)), ty = int(P(3));
        float div = P(4), bias = P(5);
        int edge = int(P(6));
        bool preserve = P(7) >= 0.5;
        int ex0 = int(P(8)), ey0 = int(P(9)), ex1 = int(P(10)), ey1 = int(P(11)), ew = ex1 - ex0, eh = ey1 - ey0;
        int to = OPW(4);
        vec4 acc = vec4(0.0);
        for (int j = 0; j < oh; j++)
            for (int i = 0; i < ow; i++) {
                int sx = p.x - tx + i, sy = p.y - ty + j;
                if (edge == 1) { sx = ex0 + imod(sx - ex0, ew); sy = ey0 + imod(sy - ey0, eh); }
                else if (edge == 0) { sx = clamp(sx, ex0, ex1 - 1); sy = clamp(sy, ey0, ey1 - 1); }
                vec4 v = inp(1, ivec2(sx, sy));
                if (preserve && v.a > 0.0) v.rgb /= v.a;
                acc += v * tab.t[to + (oh - 1 - j) * ow + (ow - 1 - i)];
            }
        float sa = inp(1, p).a;
        float oa = preserve ? sa : clamp(acc.a / div + bias, 0.0, 1.0);
        vec3 v = acc.rgb / div + bias;
        r = vec4(preserve ? clamp(v, 0.0, 1.0) * oa : clamp(v, vec3(0.0), vec3(oa)), oa);
    } else if (op == TURBULENCE) {
        g_toff = OPW(4);
        bool fractal = P(3) >= 0.5, stitch = P(4) >= 0.5;
        float px = P(9) + float(p.x), py = P(10) + float(p.y);
        vec4 q;
        for (int k = 0; k < 4; k++) {
            float v = turb(k, px, py, P(0), P(1), int(P(2)), fractal, stitch, P(5), P(6), P(7), P(8));
            q[k] = clamp(fractal ? (v + 1.0) / 2.0 : v, 0.0, 1.0);
        }
        r = vec4(q.rgb * q.a, q.a);
    } else if (op == LIGHTING) {
        float surf = P(0), kd = P(1), ks = P(2), spec = P(3);
        bool specular = P(4) >= 0.5;
        int lk = int(P(5));
        if (lk < 0) r = vec4(0.0, 0.0, 0.0, specular ? 0.0 : 1.0);
        else {
            ivec2 sz = textureSize(in1, 0);
            int W = sz.x, H = sz.y, x = p.x, y = p.y;
            int xl = x > 0 ? x - 1 : x, xr = x + 1 < W ? x + 1 : x, yt = y > 0 ? y - 1 : y, yb = y + 1 < H ? y + 1 : y;
#define AT(xx, yy) inp(1, ivec2(xx, yy)).a
            float nx = (AT(xr, yt) + 2.0 * AT(xr, y) + AT(xr, yb) - AT(xl, yt) - 2.0 * AT(xl, y) - AT(xl, yb)) * (x > 0 && x + 1 < W ? 0.25 : 0.5);
            float ny = (AT(xl, yb) + 2.0 * AT(x, yb) + AT(xr, yb) - AT(xl, yt) - 2.0 * AT(x, yt) - AT(xr, yt)) * (y > 0 && y + 1 < H ? 0.25 : 0.5);
            vec3 N = normalize(vec3(-surf * nx, -surf * ny, 1.0));
            vec3 L;
            float pz0 = surf * AT(x, y);
#undef AT
            if (lk == 0) L = vec3(P(6), P(7), P(8));
            else {
                L = vec3(P(9) - float(x), P(10) - float(y), P(11) - pz0);
                float l2 = length(L);
                if (l2 > 0.0) L /= l2;
            }
            vec3 lc = vec3(P(18), P(19), P(20));
            if (lk == 2) {
                vec3 S = vec3(P(12) - P(9), P(13) - P(10), P(14) - P(11));
                float sl = length(S);
                if (sl > 0.0) S /= sl;
                float minus = -dot(L, S);
                if (minus <= 0.0 || (P(16) >= 0.5 && minus < P(17))) lc = vec3(0.0);
                else lc *= pow(minus, P(15));
            }
            if (!specular) {
                float nl = max(dot(N, L), 0.0);
                r = vec4(clamp(kd * nl * lc, 0.0, 1.0), 1.0);
            } else {
                vec3 Hv = vec3(L.x, L.y, L.z + 1.0);
                float hl = length(Hv);
                float nh = hl > 0.0 ? max(dot(N, Hv) / hl, 0.0) : 0.0;
                vec3 q = clamp(ks * pow(nh, spec) * lc, 0.0, 1.0);
                r = vec4(q, max(max(q.r, q.g), q.b));
            }
        }
    } else if (op == GRADIENT) {
        int kind = int(P(0)), n = int(P(2)), lutn = int(P(4));
        bool rep = P(1) >= 0.5, lut = P(3) >= 0.5;
        int to = OPW(4);
        float qx = c.x - P(5), qy = c.y - P(6), t;
        if (kind == 0) t = qx * P(7) + qy * P(8) + P(9) / 2.0;
        else if (kind == 1) t = sqrt((qx / P(10)) * (qx / P(10)) + (qy / P(11)) * (qy / P(11))) * P(10);
        else { t = degrees(atan(qx, -qy)) - P(12); t = mod(t, 360.0); }
        float p0 = tab.t[to], pn = tab.t[to + (n - 1) * 5];
        bool wrap = rep && n > 1 && pn > p0;
        if (wrap) t = p0 + mod(t - p0, pn - p0);
        if (rep && n > 1 && !(pn > p0)) r = vec4(tab.t[to + (n - 1) * 5 + 1], tab.t[to + (n - 1) * 5 + 2], tab.t[to + (n - 1) * 5 + 3], tab.t[to + (n - 1) * 5 + 4]);
        else if (t <= p0) r = vec4(tab.t[to + 1], tab.t[to + 2], tab.t[to + 3], tab.t[to + 4]);
        else {
            int b = to + (n - 1) * 5;
            r = vec4(tab.t[b + 1], tab.t[b + 2], tab.t[b + 3], tab.t[b + 4]);
            for (int i = 1; i < n; i++) {
                int bi = to + i * 5, ba = bi - 5;
                float pi = tab.t[bi], pa = tab.t[ba];
                if (t < pi) {
                    float f = pi > pa ? (t - pa) / (pi - pa) : 1.0;
                    if (lut && t >= pa && i <= 63) {
                        // (the method's colors, between the two nearest entries)
                        float fk = f * float(lutn);
                        int k = clamp(int(floor(fk)), 0, lutn - 1);
                        float u = clamp(fk - float(k), 0.0, 1.0);
                        int lb = to + n * 5 + ((i - 1) * (lutn + 1) + k) * 4;
                        vec4 c0 = vec4(tab.t[lb], tab.t[lb + 1], tab.t[lb + 2], tab.t[lb + 3]);
                        vec4 c1 = vec4(tab.t[lb + 4], tab.t[lb + 5], tab.t[lb + 6], tab.t[lb + 7]);
                        r = c0 * (1.0 - u) + c1 * u;
                    } else {
                        vec4 ca = vec4(tab.t[ba + 1], tab.t[ba + 2], tab.t[ba + 3], tab.t[ba + 4]);
                        vec4 cb = vec4(tab.t[bi + 1], tab.t[bi + 2], tab.t[bi + 3], tab.t[bi + 4]);
                        r = ca + (cb - ca) * f;
                    }
                    break;
                }
            }
        }
    } else if (op == IMAGE) {
        float ox = P(0), oy = P(1), dw = P(2), dh = P(3);
        ivec2 isz = textureSize(in1, 0);
        if (c.x >= ox && c.y >= oy && c.x < ox + dw && c.y < oy + dh && dw > 0.0 && dh > 0.0) {
            int sx = min(int((c.x - ox) * float(isz.x) / dw), isz.x - 1), sy = min(int((c.y - oy) * float(isz.y) / dh), isz.y - 1);
            r = inp(1, ivec2(sx, sy));
        }
    }
    o_color = r;
}
