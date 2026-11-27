/* scroll_curve.h - a smooth scroll's offset over time, as Chrome animates a
 * wheel or key scroll (cc/animation/scroll_offset_animation_curve.cc, its
 * "impulse" curves): a cubic Bezier from where it starts to its target, over
 * 1.5 ms a pixel (200 to 500 ms); a scroll that comes while one runs makes a
 * new curve from where it is to the sum, starting at the speed it had.
 *
 * The UI starts and retargets them (ui_main.c) and sends each to the GPU
 * process (UG_SCROLL_CURVE), which shows the page at the curve's offset at
 * every vsync, as Chrome's compositor does, while the UI sends the tab the
 * steps (UT_SCROLL) that bring it there too.  Both read the same clock
 * (QueryPerformanceCounter, ms), so both put the same curve at the same
 * place. */
#ifndef SCROLL_CURVE_H
#define SCROLL_CURVE_H

#include <math.h>
#include <stdbool.h>

typedef struct ScrollCurve {
    double t0, dur;             /* ms, the shared clock */
    double from, to;            /* offsets (the UI's running sum of a tab's smooth scrolls) */
    double x1, y1, x2, y2;      /* the timing function, cubic-bezier(x1, y1, x2, y2) */
} ScrollCurve;

#define SC_IMPULSE_X1 0.25
#define SC_IMPULSE_X2 0.0
#define SC_IMPULSE_Y2 1.0
#define SC_MIN_MS 200.0
#define SC_MAX_MS 500.0
#define SC_MS_PER_PX 1.5

static inline double sc_bez(double a, double b, double s) {
    /* (one coordinate of the Bezier from 0 to 1 through a and b) */
    double u = 1.0 - s;
    return 3.0 * u * u * s * a + 3.0 * u * s * s * b + s * s * s;
}
static inline double sc_bez_d(double a, double b, double s) {
    double u = 1.0 - s;
    return 3.0 * u * u * a + 6.0 * u * s * (b - a) + 3.0 * s * s * (1.0 - b);
}

/* The Bezier's parameter where its x is x (bisection after Newton, as a
 * timing function is solved). */
static inline double sc_solve(const ScrollCurve *c, double x) {
    double s = x;
    for (int i = 0; i < 8; i++) {
        double e = sc_bez(c->x1, c->x2, s) - x, d = sc_bez_d(c->x1, c->x2, s);
        if (fabs(e) < 1e-7) return s;
        if (fabs(d) < 1e-6) break;
        s -= e / d;
    }
    double lo = 0.0, hi = 1.0;
    s = x;
    for (int i = 0; i < 40; i++) {
        double v = sc_bez(c->x1, c->x2, s);
        if (fabs(v - x) < 1e-7) break;
        if (v < x) lo = s; else hi = s;
        s = (lo + hi) * 0.5;
    }
    return s;
}

static inline bool sc_running(const ScrollCurve *c, double t) { return c->dur > 0.0 && t < c->t0 + c->dur; }

/* The offset at time t. */
static inline double sc_at(const ScrollCurve *c, double t) {
    if (c->dur <= 0.0 || t >= c->t0 + c->dur) return c->to;
    if (t <= c->t0) return c->from;
    double s = sc_solve(c, (t - c->t0) / c->dur);
    return c->from + (c->to - c->from) * sc_bez(c->y1, c->y2, s);
}

/* Its speed at time t, px a ms. */
static inline double sc_velocity(const ScrollCurve *c, double t) {
    if (c->dur <= 0.0 || t >= c->t0 + c->dur || t < c->t0) return 0.0;
    double s = sc_solve(c, (t - c->t0) / c->dur);
    double dx = sc_bez_d(c->x1, c->x2, s), dy = sc_bez_d(c->y1, c->y2, s);
    if (fabs(dx) < 1e-9) return 0.0;
    return (c->to - c->from) / c->dur * (dy / dx);
}

static inline double sc_duration(double distance) {
    double ms = fabs(distance) * SC_MS_PER_PX;
    return ms < SC_MIN_MS ? SC_MIN_MS : ms > SC_MAX_MS ? SC_MAX_MS : ms;
}

/* A curve from `from` to `to` starting at time t with speed v (px a ms, 0 at
 * rest): Chrome's ImpulseCurveWithInitialSlope. */
static inline ScrollCurve sc_make(double t, double from, double to, double v) {
    ScrollCurve c;
    c.t0 = t;
    c.from = from;
    c.to = to;
    c.dur = sc_duration(to - from);
    double slope = (to != from) ? v * c.dur / (to - from) : 0.0;     /* (in the curve's unit square) */
    if (slope < 0.0) slope = 0.0;
    c.x1 = SC_IMPULSE_X1;
    c.y1 = 1.0;
    if (c.x1 * slope < 1.0) c.y1 = c.x1 * slope;
    else c.x1 = c.y1 / slope;
    c.x2 = SC_IMPULSE_X2;
    c.y2 = SC_IMPULSE_Y2;
    return c;
}

#endif
