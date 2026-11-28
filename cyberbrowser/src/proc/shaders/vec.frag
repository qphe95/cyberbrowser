#version 450
// Vector drawing (TG_IMAGE_VEC, gpu_vk.c vk_texture_vec): one pixel of a
// path's fill, its coverage as plutovg's rasterizer (FreeType's gray one)
// finds it, by the area of the pixel the outline covers, and its paint as
// plutovg's blend applies it (svg_render.c records both).  A fill draws over
// its layer (premultiplied, blended over); a clip writes its coverage.

layout(std430, set = 0, binding = 0) readonly buffer Ops { uint w[]; } ops;    // TgVecOp records, 32 words each
layout(std430, set = 0, binding = 1) readonly buffer Tab { float t[]; } tab;   // segments, color tables

layout(set = 1, binding = 0) uniform sampler2D paint_tex;   // a texture paint's layer or image
layout(set = 1, binding = 1) uniform sampler2D clip_tex;    // the clip read (its coverage in .a)

// (tex: 0 none, 1 premultiplied (a layer, an image the GPU drew), 2 straight
// (an uploaded image); clip: 1 a clip read; mode: 0 a fill, 1 a clip)
layout(push_constant) uniform Push {
    int op, tex, clip, mode;
} pc;

layout(location = 0) out vec4 o_color;

int g_base;
// (a mod n in 0 .. n - 1: GLSL's % is undefined for a negative a)
int imod(int a, int n) { return a >= 0 ? a % n : (n - ((-a) % n)) % n; }
uint W(int i) { return ops.w[g_base + i]; }
float P(int i) { return uintBitsToFloat(ops.w[g_base + 16 + i]); }

// (the area to the right of an edge at u in a pixel's row, u from the pixel's left edge: its integral)
float area_r(float u) {
    if (u <= 0.0) return u;
    if (u >= 1.0) return 0.5;
    return u - 0.5 * u * u;
}

// The pixel's signed coverage: the outline's edges' windings, each over the
// part of the pixel to its right, as an area.
float winding(int so, int sn, vec2 px) {
    float acc = 0.0;
    float top = px.y, bot = px.y + 1.0;
    for (int i = 0; i < sn; i++) {
        int b = so + i * 4;
        float x0 = tab.t[b], y0 = tab.t[b + 1], x1 = tab.t[b + 2], y1 = tab.t[b + 3];
        if (y0 == y1) continue;
        float dir = 1.0;
        if (y0 > y1) { float tx = x0; x0 = x1; x1 = tx; float ty = y0; y0 = y1; y1 = ty; dir = -1.0; }
        float ya = max(y0, top), yb = min(y1, bot);
        if (yb <= ya) continue;
        float k = (x1 - x0) / (y1 - y0);
        float ua = x0 + (ya - y0) * k - px.x, ub = x0 + (yb - y0) * k - px.x;
        float avg;
        if (abs(ub - ua) < 1e-4) {
            float um = 0.5 * (ua + ub);
            avg = clamp(1.0 - um, 0.0, 1.0);
        } else {
            // (the mean over x of the part of the row right of the edge: 1 left of the pixel, 0 right of it)
            avg = (area_r(ub) - area_r(ua)) / (ub - ua);
            avg = clamp(avg, 0.0, 1.0);
        }
        acc += dir * (yb - ya) * avg;
    }
    return acc;
}

// (its coverage, of 255, as FreeType's: the area to 256ths, the rule applied)
int coverage(vec2 px) {
    int sn = int(W(5));
    if (sn <= 0) return 0;
    float acc = abs(winding(int(W(4)), sn, px));
    float c;
    if (W(3) == 1u) {
        c = acc - 2.0 * floor(acc * 0.5);
        if (c > 1.0) c = 2.0 - c;
    } else c = min(acc, 1.0);
    return min(int(c * 256.0 + 1e-3), 255);
}

// ---- paints (plutovg-blend.c) ----
vec4 argb(uint v) {
    return vec4(float((v >> 16) & 255u), float((v >> 8) & 255u), float(v & 255u), float(v >> 24)) / 255.0;
}
int grad_clamp(int ipos) {
    uint sp = W(8) & 3u;
    if (sp == 2u) ipos = imod(ipos, 1024);
    else if (sp == 1u) { ipos = imod(ipos, 2048); if (ipos >= 1024) ipos = 2047 - ipos; }
    else ipos = clamp(ipos, 0, 1023);
    return ipos;
}
vec4 grad_at(int ipos) { return argb(floatBitsToUint(tab.t[int(W(7)) + grad_clamp(ipos)])); }

vec4 texel(ivec2 q) {
    vec4 c = texelFetch(paint_tex, q, 0);
    if (pc.tex == 2) c = vec4(floor(c.rgb * c.a * 255.0 + 0.5) / 255.0, c.a);   // (as plutovg's ARGB of an image)
    return c;
}
uvec4 texel8(ivec2 q) { return uvec4(texel(q) * 255.0 + 0.5); }

vec4 paint_at(vec2 c) {
    uint kind = W(6);
    if (kind == 0u) return vec4(P(0), P(1), P(2), P(3));
    float ma = P(0), mb = P(1), mc = P(2), md = P(3), me = P(4), mf = P(5);
    float rx = mc * c.y + ma * c.x + me, ry = md * c.y + mb * c.x + mf;
    if (kind == 1u) {
        float l = P(9);
        if (l == 0.0) return grad_at(0);
        float t = (P(6) * rx + P(7) * ry + P(8)) * 1023.0;
        int fx = int(t * 256.0);
        return grad_at((fx + 128) >> 8);
    }
    if (kind == 2u) {
        float dx = P(6), dy = P(7), dr = P(8), sqrfr = P(9), a = P(10), fr = P(13);
        if (a == 0.0) return vec4(0.0);
        rx -= P(11);
        ry -= P(12);
        float inv_a = 1.0 / (2.0 * a);
        float B = 2.0 * (dr * fr + rx * dx + ry * dy);
        float det = (B * B - 4.0 * a * (sqrfr - (rx * rx + ry * ry))) * inv_a * inv_a;
        float bq = B * inv_a;
        if ((W(8) & 4u) != 0u) {
            if (det < 0.0) return vec4(0.0);
            float w = sqrt(det) - bq;
            if (fr + dr * w < 0.0) return vec4(0.0);
            return grad_at(int(w * 1023.0 + 0.5));
        }
        float w = sqrt(max(det, 0.0)) - bq;
        return grad_at(int(w * 1023.0 + 0.5));
    }
    // a texture
    if (pc.tex == 0) return vec4(0.0);
    ivec2 ts = textureSize(paint_tex, 0);
    int iw = ts.x, ih = ts.y;
    bool tiled = (W(8) & 1u) != 0u;
    ivec2 px = ivec2(floor(c));
    if (ma == 1.0 && mb == 0.0 && mc == 0.0 && md == 1.0) {
        int sx = int(me) + px.x, sy = int(mf) + px.y;
        if (tiled) {
            sx = imod(sx, iw);
            sy = imod(sy, ih);
        } else if (sx < 0 || sy < 0 || sx >= iw || sy >= ih) return vec4(0.0);
        return texel(ivec2(sx, sy));
    }
    int fx = int(rx * 65536.0), fy = int(ry * 65536.0);
    if (!tiled) {
        int sx = fx >> 16, sy = fy >> 16;
        if (sx < 0 || sy < 0 || sx >= iw || sy >= ih) return vec4(0.0);
        return texel(ivec2(sx, sy));
    }
    if (abs(mb) > 1e-6 || abs(mc) > 1e-6) {
        fx -= 32768;
        fy -= 32768;
        int x1 = imod(fx >> 16, iw), y1 = imod(fy >> 16, ih);
        int x2 = (x1 + 1) % iw, y2 = (y1 + 1) % ih;
        uint distx = uint((fx & 0xffff) >> 8), disty = uint((fy & 0xffff) >> 8);
        uvec4 tl = texel8(ivec2(x1, y1)), tr = texel8(ivec2(x2, y1)), bl = texel8(ivec2(x1, y2)), br = texel8(ivec2(x2, y2));
        uvec4 xt = (tl * (256u - distx) + tr * distx) >> 8, xb = (bl * (256u - distx) + br * distx) >> 8;
        return vec4((xt * (256u - disty) + xb * disty) >> 8) / 255.0;
    }
    int sx = imod(fx >> 16, iw), sy = imod(fy >> 16, ih);
    return texel(ivec2(sx, sy));
}

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    if (pc.mode == 2) {
        // (the image made: layer 0's colors unpremultiplied, as an image's are kept)
        vec4 c = texelFetch(paint_tex, p, 0);
        // (rounded here to 255ths, as plutovg's (c * 255 + a / 2) / a: the store into 8 bits need not round to nearest)
        o_color = c.a > 0.0 ? floor(vec4(clamp(c.rgb / c.a, 0.0, 1.0), clamp(c.a, 0.0, 1.0)) * 255.0 + 0.5) / 255.0 : vec4(0.0);
        return;
    }
    g_base = pc.op * 32;
    vec2 px = vec2(p);
    // (past its box: nothing there)
    bool in_box = px.x >= P(-4) && px.y >= P(-3) && px.x < P(-2) && px.y < P(-1);
    int cov = in_box ? coverage(px) : 0;
    if (pc.clip == 1) {
        int ca = int(texelFetch(clip_tex, p, 0).a * 255.0 + 0.5);
        cov = cov * ca / 255;
    }
    if (pc.mode == 1) {
        float a = float(cov) / 255.0;
        o_color = vec4(a);
        return;
    }
    if (cov == 0) discard;
    vec4 s = paint_at(px + 0.5);
    if (W(6) == 3u) cov = (cov * int(P(6))) >> 8;   // (a texture's opacity)
    if (s.a <= 0.0 || cov == 0) discard;
    // (blended as the pipelines blend, straight colors over: the same as s premultiplied, times the coverage, over)
    o_color = vec4(clamp(s.rgb / s.a, 0.0, 1.0), s.a * (float(cov) / 255.0));
}
