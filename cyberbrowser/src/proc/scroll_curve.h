/* scroll_curve.h - a smooth scroll's offset over time: a critically damped
 * spring pulling the offset to its target, as Firefox's smooth wheel
 * scrolling moves (its "MSD" physics).  A wheel notch or a scrolling key
 * moves the target; the offset follows with a speed that never jumps, so a
 * run of notches scrolls at a steady speed instead of surging at each one
 * (an ease-out curve per notch, Chrome's "impulse" one tried first, raced
 * ahead after every notch and slowed before the next).  It settles in about
 * a quarter of a second and never goes past its target.
 *
 * The UI starts and retargets them (ui_main.c) and sends each to the GPU
 * process (UG_SCROLL_CURVE), which shows the page at the spring's offset at
 * every frame, while the UI sends the tab the steps (UT_SCROLL) that bring
 * it there too.  Both read the same clock (QueryPerformanceCounter, ms), and
 * the spring is closed-form, so both put it at the same place.
 *
 * A curve from `from` at time t0 with speed v0 (px a ms) toward `to`, of
 * stiffness w (1/ms): offset(t) = to + (e0 + (v0 + w e0) d) exp(-w d), with
 * e0 = from - to and d = t - t0.  In the struct (its fields as UgScrollCurve
 * carries them): x1 v0, y1 w; dur, when it is within half a pixel at rest. */
#ifndef SCROLL_CURVE_H
#define SCROLL_CURVE_H

#include <math.h>
#include <stdbool.h>

typedef struct ScrollCurve {
    double t0, dur;             /* ms, the shared clock */
    double from, to;            /* offsets (the UI's running sum of a tab's smooth scrolls) */
    double x1, y1, x2, y2;      /* x1: the speed at t0 (px a ms), y1: the stiffness w (1/ms); x2, y2 unused */
} ScrollCurve;

/* (1/ms: a notch's 100 px within half a pixel in about 250 ms) */
#define SC_STIFFNESS 0.026

static inline bool sc_running(const ScrollCurve *c, double t) { return c->dur > 0.0 && t < c->t0 + c->dur; }

/* The offset at time t. */
static inline double sc_at(const ScrollCurve *c, double t) {
    if (c->dur <= 0.0 || t >= c->t0 + c->dur) return c->to;
    if (t <= c->t0) return c->from;
    double d = t - c->t0, w = c->y1, e0 = c->from - c->to;
    return c->to + (e0 + (c->x1 + w * e0) * d) * exp(-w * d);
}

/* Its speed at time t, px a ms. */
static inline double sc_velocity(const ScrollCurve *c, double t) {
    if (c->dur <= 0.0 || t >= c->t0 + c->dur || t < c->t0) return 0.0;
    double d = t - c->t0, w = c->y1, e0 = c->from - c->to, v0 = c->x1;
    return (v0 - w * (v0 + w * e0) * d) * exp(-w * d);
}

/* A curve from `from` to `to` starting at time t with speed v (px a ms, 0 at
 * rest).  (A speed toward the target past what the spring can stop in time,
 * w times the distance, would carry it past: no more than that.) */
static inline ScrollCurve sc_make(double t, double from, double to, double v) {
    ScrollCurve c;
    c.t0 = t;
    c.from = from;
    c.to = to;
    c.y1 = SC_STIFFNESS;
    double e0 = from - to, most = c.y1 * fabs(e0);
    if (e0 < 0 && v > most) v = most;
    if (e0 > 0 && v < -most) v = -most;
    if (e0 == 0.0) v = 0.0;
    c.x1 = v;
    c.x2 = c.y2 = 0.0;
    /* (when it is within half a pixel, and slower than a pixel in 100 ms) */
    c.dur = 0.0;
    for (double d = 4.0; d <= 3000.0; d += 4.0) {
        c.dur = d;
        double ex = (e0 + (v + c.y1 * e0) * d) * exp(-c.y1 * d);
        double vx = (v - c.y1 * (v + c.y1 * e0) * d) * exp(-c.y1 * d);
        if (fabs(ex) < 0.5 && fabs(vx) < 0.01) break;
    }
    if (e0 == 0.0 && v == 0.0) c.dur = 0.0;
    return c;
}

#endif
