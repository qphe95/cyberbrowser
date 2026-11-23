/*
 * smil.js - SVG animation (SVG Animations 2 / SMIL): <animate>, <set>, <animateTransform>, <animateMotion> and
 * SVGAnimationElement's methods, each outermost <svg>'s document timeline (pauseAnimations, setCurrentTime ...).
 * Each sample works out every animation element's interval at the timeline's time (begin and end lists: offsets,
 * syncbases, events, beginElement), its simple time, and its value (values / from / to / by, calcMode, keyTimes,
 * keySplines, additive, accumulate), then puts the results where they are read: CSS properties as the element's SMIL
 * declarations (__cyberAnimStyle(el, text, 6), browser/anim_api.c), attributes as animVal (svg_dom.js
 * __cyberSmilVals), motion as a transform.  Installed by platform_api_install (fn(global, window)); nothing runs
 * until a document has an animation element.
 */
(function (global, win) {
'use strict';
if (!global.document || typeof global.SVGElement !== 'function' || typeof global.SVGAnimationElement !== 'function') return;
var SVGNS = 'http://www.w3.org/2000/svg', XLINK = 'http://www.w3.org/1999/xlink';
var ANIM_SEL = 'animate, set, animateTransform, animateMotion, animateColor';
var setStyle = global.__cyberAnimStyle, SMILV = global.__cyberSmilVals;
var DE = global.DOMException;
function TE(m) { return new TypeError(m); }
function now() { return global.performance ? global.performance.now() / 1000 : Date.now() / 1000; }
function isAnim(el) { return el && el.namespaceURI === SVGNS && /^(animate|set|animateTransform|animateMotion|animateColor)$/.test(el.localName); }

/* ---- clock values (SMIL 3 "Clock values") ---- */
function clock(s) {
    s = String(s).trim();
    var m;
    if ((m = /^(\d+):([0-5]\d):([0-5]\d(?:\.\d+)?)$/.exec(s))) return +m[1] * 3600 + +m[2] * 60 + +m[3];
    if ((m = /^([0-5]\d):([0-5]\d(?:\.\d+)?)$/.exec(s))) return +m[1] * 60 + +m[2];
    if ((m = /^(\d+(?:\.\d+)?|\.\d+)(h|min|s|ms)?$/.exec(s))) {
        var n = +m[1];
        return m[2] === 'h' ? n * 3600 : m[2] === 'min' ? n * 60 : m[2] === 'ms' ? n / 1000 : n;
    }
    return NaN;
}
/* (a begin or end list: its items) */
function parseTimeList(s) {
    if (s === null || s === undefined) return null;
    var out = [];
    String(s).split(';').forEach(function (raw) {
        var t = raw.trim();
        if (!t) return;
        if (t === 'indefinite') { out.push({ type: 'indefinite' }); return; }
        var off = 0, m = /^(.*?)\s*([+-])\s*([^+-]+)$/.exec(t);
        var c = clock(t.replace(/^\+/, ''));
        if (/^[+-]/.test(t) || isFinite(c)) {
            var v = clock(t.replace(/^[+-]\s*/, ''));
            if (isFinite(v)) { out.push({ type: 'offset', t: t[0] === '-' ? -v : v }); return; }
            out.push({ type: 'bad' });
            return;
        }
        var head = t;
        if (m && isFinite(clock(m[3]))) { head = m[1]; off = (m[2] === '-' ? -1 : 1) * clock(m[3]); }
        /* (an id, with "\" escaping a "." in it, then "." and the rest) */
        var id = null, rest = head, k = -1;
        for (var i = 0; i < head.length; i++) {
            if (head[i] === '\\') { i++; continue; }
            if (head[i] === '.') { k = i; break; }
        }
        if (k >= 0) { id = head.slice(0, k).replace(/\\(.)/g, '$1'); rest = head.slice(k + 1); }
        else rest = head.replace(/\\(.)/g, '$1');
        var rm;
        if (rest === 'begin' || rest === 'end') { if (id) out.push({ type: 'sync', id: id, which: rest, off: off }); else out.push({ type: 'bad' }); return; }
        if ((rm = /^repeat\((\d+)\)$/.exec(rest))) { out.push({ type: 'repeat', id: id, n: +rm[1], off: off }); return; }
        if (/^(accessKey|wallclock)\(/.test(rest)) { out.push({ type: 'bad' }); return; }
        if (/^[A-Za-z_][\w-]*$/.test(rest)) { out.push({ type: 'event', id: id, name: rest, off: off }); return; }
        out.push({ type: 'bad' });
    });
    return out;
}

/* ---- per element state ---- */
var ST = new WeakMap();
function stateOf(el) {
    var s = ST.get(el);
    if (!s) { s = { dynBegin: [], dynEnd: [], listening: {}, last: null, repeatTimes: [] }; ST.set(el, s); }
    return s;
}
function attr(el, n) { return el.getAttribute(n); }
function hrefOf(el) { return el.getAttribute('href') !== null ? el.getAttribute('href') : el.getAttributeNS(XLINK, 'href'); }
function targetOf(el) {
    var h = hrefOf(el);
    if (h !== null) {
        var m = /^\s*#(.+?)\s*$/.exec(h);
        if (!m) return null;
        var d = el.ownerDocument, r = d && d.getElementById(m[1]);
        return r || null;
    }
    var p = el.parentNode;
    return p && p.nodeType === 1 ? p : null;
}
function byId(el, id) { var d = el.ownerDocument; return d ? d.getElementById(id) : null; }

/* ---- timelines: each outermost <svg>'s ---- */
var TL = new WeakMap();
function rootOf(el) {
    var r = null;
    for (var a = el; a && a.nodeType === 1; a = a.parentNode) if (a.namespaceURI === SVGNS && a.localName === 'svg') r = a;
    return r;
}
function timeline(root) {
    var t = TL.get(root);
    if (!t) { t = { start: loadTime !== null ? loadTime : now(), paused: false, pausedAt: 0 }; TL.set(root, t); }
    return t;
}
function timeOf(t) { return t.paused ? t.pausedAt : now() - t.start; }
var loadTime = null;

/* ---- simple and active durations ---- */
function simpleDur(el) {
    var d = attr(el, 'dur');
    if (d === null || d.trim() === 'indefinite') return Infinity;
    if (d.trim() === 'media') return Infinity;
    var v = clock(d);
    return isFinite(v) && v > 0 ? v : (isFinite(v) && v === 0 ? NaN : Infinity);
}
function activeDur(el) {
    var d = simpleDur(el);
    var rc = attr(el, 'repeatCount'), rd = attr(el, 'repeatDur');
    var rcv = rc === null ? null : rc.trim() === 'indefinite' ? Infinity : (+rc > 0 ? +rc : null);
    var rdv = rd === null ? null : rd.trim() === 'indefinite' ? Infinity : (isFinite(clock(rd)) ? clock(rd) : null);
    var ad;
    if (isNaN(d)) ad = 0;
    else if (rcv === null && rdv === null) ad = d;
    else {
        var p1 = rcv === null ? Infinity : d * rcv, p2 = rdv === null ? Infinity : rdv;
        ad = Math.min(p1, p2);
        if (rcv !== null && rcv !== Infinity && d === Infinity) ad = rdv === null ? Infinity : rdv;
    }
    var hasEnd = attr(el, 'end') !== null;
    if (hasEnd && attr(el, 'dur') === null && rcv === null && rdv === null) ad = Infinity;
    var mn = attr(el, 'min'), mx = attr(el, 'max');
    var mnv = mn === null ? 0 : clock(mn), mxv = mx === null || mx.trim() === 'indefinite' ? Infinity : clock(mx);
    if (!isFinite(mnv) || mnv < 0) mnv = 0;
    if (!(mxv >= 0)) mxv = Infinity;
    if (mnv > mxv) { mnv = 0; mxv = Infinity; }
    return { ad: ad, min: mnv, max: mxv, simple: d };
}

/* ---- intervals ---- */
function resolveTimes(el, list, dyn, depth, which) {
    var out = [];
    if (list) list.forEach(function (it) {
        if (it.type === 'offset') out.push(it.t);
        else if (it.type === 'sync') {
            var ref = byId(el, it.id);
            if (!ref || !isAnim(ref) || depth > 20) return;
            intervals(ref, depth + 1).forEach(function (iv) {
                var v = it.which === 'begin' ? iv.b : iv.e;
                if (isFinite(v)) out.push(v + it.off);
            });
        } else if (it.type === 'repeat') {
            var r = byId(el, it.id);
            if (!r || !isAnim(r) || depth > 20) return;
            var sr = stateOf(r);
            intervals(r, depth + 1).forEach(function (iv) {
                var d = simpleDur(r);
                if (it.n >= 1 && isFinite(d) && d > 0 && iv.b + it.n * d < iv.e) out.push(iv.b + it.n * d + it.off);
            });
            void sr;
        }
    });
    dyn.forEach(function (t) { out.push(t); });
    out.sort(function (a, b) { return a - b; });
    return out;
}
var ivCache = null;
function intervals(el, depth) {
    depth = depth || 0;
    if (ivCache && ivCache.has(el)) return ivCache.get(el);
    if (ivCache) ivCache.set(el, []);      /* (a cycle: none) */
    var s = stateOf(el);
    var bl = parseTimeList(attr(el, 'begin'));
    if (!bl) bl = [{ type: 'offset', t: 0 }];
    var el_ = parseTimeList(attr(el, 'end'));
    var B = resolveTimes(el, bl, s.dynBegin, depth, 'begin');
    var E = resolveTimes(el, el_, s.dynEnd, depth, 'end');
    var endOnlyOffsets = el_ && el_.length && el_.every(function (x) { return x.type === 'offset'; }) && !s.dynEnd.length;
    var D = activeDur(el);
    var restart = (attr(el, 'restart') || 'always').trim();
    var out = [];
    for (var i = 0; i < B.length; i++) {
        var b = B[i];
        var prev = out[out.length - 1];
        if (prev) {
            if (b === prev.b) continue;
            if (restart === 'never') break;
            if (b < prev.e) {
                if (restart === 'whenNotActive' || b < prev.b) continue;
                prev.e = b;      /* (restart: the interval ends where the next begins) */
            }
        }
        var e = b + D.ad;
        var ei = -1;
        for (var k = 0; k < E.length; k++) if (E[k] > b || (E[k] === b && D.ad === 0)) { ei = k; break; }
        if (ei >= 0) e = Math.min(e, E[ei]);
        else if (endOnlyOffsets && E.length) continue;          /* (every end before it: no interval) */
        var len = e - b;
        if (len > D.max) len = D.max;
        if (len < D.min && D.min <= (ei >= 0 ? Infinity : Infinity)) len = Math.max(len, D.min);
        e = b + len;
        if (e < 0 && !(b === e)) continue;
        out.push({ b: b, e: e });
    }
    if (ivCache) ivCache.set(el, out);
    return out;
}

/* ---- the state at time t: inactive, active or frozen, and where in its simple duration ---- */
function stateAt(el, t) {
    var ivs = intervals(el, 0), iv = null, idx = -1;
    for (var i = 0; i < ivs.length; i++) if (ivs[i].b <= t) { iv = ivs[i]; idx = i; }
    if (!iv) return null;
    var D = activeDur(el), d = D.simple;
    var fill = (attr(el, 'fill') || 'remove').trim();
    var active = t < iv.e;
    if (!active && fill !== 'freeze') return { iv: iv, idx: idx, active: false, frozen: false };
    var tau = active ? t - iv.b : iv.e - iv.b;
    var iter = 0, frac = 0;
    if (isNaN(d)) { frac = 0; }
    else if (!isFinite(d)) { frac = 0; iter = 0; }
    else {
        iter = Math.floor(tau / d + 1e-9);
        frac = (tau - iter * d) / d;
        if (frac < 1e-9) frac = 0;
        if (!active && tau > 0 && frac === 0) { iter -= 1; frac = 1; }
        if (active && frac >= 1) frac = 1;
    }
    return { iv: iv, idx: idx, active: active, frozen: !active, iter: Math.max(0, iter), frac: frac, simple: d };
}

/* ---- values ---- */
var NUM = /[-+]?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?/g;
function tok(s) {
    s = String(s);
    var nums = [], parts = [], last = 0, m;
    NUM.lastIndex = 0;
    while ((m = NUM.exec(s))) { parts.push(s.slice(last, m.index)); nums.push(+m[0]); last = m.index + m[0].length; }
    parts.push(s.slice(last));
    return { nums: nums, parts: parts, key: parts.map(function (p) { return p.replace(/[\s,]+/g, ' ').trim(); }).join('#') };
}
function untok(t, nums) {
    var s = '';
    for (var i = 0; i < nums.length; i++) s += t.parts[i] + fmtN(nums[i]);
    return s + t.parts[nums.length];
}
function fmtN(n) { var r = +n.toFixed(6); return String(Object.is(r, -0) ? 0 : r); }

/* (a color: [r, g, b, a] in 0..255; null: not one) */
var probe = null;
function colorOf(v, ctxEl) {
    v = String(v).trim();
    var m;
    if ((m = /^#([0-9a-f]{3,8})$/i.exec(v))) {
        var h = m[1];
        if (h.length === 3 || h.length === 4) h = h.split('').map(function (c) { return c + c; }).join('');
        if (h.length !== 6 && h.length !== 8) return null;
        return [parseInt(h.slice(0, 2), 16), parseInt(h.slice(2, 4), 16), parseInt(h.slice(4, 6), 16), h.length === 8 ? parseInt(h.slice(6, 8), 16) / 255 : 1];
    }
    if ((m = /^rgba?\(\s*([^)]*)\)$/i.exec(v))) {
        var p = m[1].split(/[\s,/]+/).filter(Boolean);
        if (p.length < 3) return null;
        var ch = function (x) { return /%$/.test(x) ? parseFloat(x) * 2.55 : parseFloat(x); };
        return [ch(p[0]), ch(p[1]), ch(p[2]), p.length > 3 ? (/%$/.test(p[3]) ? parseFloat(p[3]) / 100 : parseFloat(p[3])) : 1];
    }
    if (/^(none|inherit|initial|unset|url\()/i.test(v) || /^[-+.\d]/.test(v)) return null;
    /* (a name, currentColor, another form: as the engine computes it) */
    try {
        var d = global.document, host = ctxEl && ctxEl.isConnected ? ctxEl : d.documentElement;
        if (!probe) probe = d.createElementNS(SVGNS, 'g');
        probe.style.color = '';
        probe.style.color = v;
        if (!probe.style.color) return null;
        host.appendChild(probe);
        var c = global.getComputedStyle(probe).color;
        probe.remove();
        return c && c !== String(v) ? colorOf(c, null) : null;
    } catch (e) { return null; }
}
function colorStr(c) {
    var cl = function (x) { return Math.max(0, Math.min(255, Math.round(x))); };
    var a = Math.max(0, Math.min(1, c[3]));
    return a >= 1 ? 'rgb(' + cl(c[0]) + ', ' + cl(c[1]) + ', ' + cl(c[2]) + ')' : 'rgba(' + cl(c[0]) + ', ' + cl(c[1]) + ', ' + cl(c[2]) + ', ' + fmtN(a) + ')';
}
var COLOR_PROPS = /^(fill|stroke|color|stop-color|flood-color|lighting-color)$/;

/* ---- path data: parsed, made absolute, interpolated ---- */
var PATH_ARGS = { M: 2, L: 2, H: 1, V: 1, C: 6, S: 4, Q: 4, T: 2, A: 7, Z: 0 };
function parsePath(d) {
    var segs = [], re = /([MLHVCSQTAZmlhvcsqtaz])|([-+]?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?)/g, m, cur = null, nums = [];
    var flush = function () {
        if (!cur) return true;
        var n = PATH_ARGS[cur.toUpperCase()];
        if (n === 0) { segs.push({ c: cur, a: [] }); return nums.length === 0; }
        if (nums.length === 0 || nums.length % n) return false;
        for (var i = 0; i < nums.length; i += n) {
            segs.push({ c: i === 0 ? cur : (cur === 'M' ? 'L' : cur === 'm' ? 'l' : cur), a: nums.slice(i, i + n) });
        }
        return true;
    };
    /* (anything but commands, numbers, spaces and commas: not path data) */
    if (/[^MLHVCSQTAZmlhvcsqtaz0-9eE+\-.\s,]/.test(String(d || ''))) return null;
    while ((m = re.exec(String(d || '')))) {
        if (m[1]) { if (!flush()) return null; cur = m[1]; nums = []; }
        else { if (!cur) return null; nums.push(+m[2]); }
    }
    if (!flush()) return null;
    return segs;
}
/* (seg's arguments made absolute or relative, from the point (x, y)) */
function toggleSeg(seg, x, y) {
    var up = seg.c.toUpperCase(), abs = seg.c === up, a = seg.a.slice(), sgn = abs ? -1 : 1;
    var dx = x * sgn, dy = y * sgn;
    if (up === 'H') a[0] += dx;
    else if (up === 'V') a[0] += dy;
    else if (up === 'A') { a[5] += dx; a[6] += dy; }
    else for (var i = 0; i < a.length; i += 2) { a[i] += dx; a[i + 1] += dy; }
    return { c: abs ? up.toLowerCase() : up, a: a };
}
function pathPoints(segs) {
    /* (the current point before each segment) */
    var x = 0, y = 0, sx = 0, sy = 0, out = [];
    segs.forEach(function (s) {
        out.push([x, y]);
        var up = s.c.toUpperCase(), rel = s.c !== up, a = s.a;
        if (up === 'Z') { x = sx; y = sy; return; }
        if (up === 'H') { x = rel ? x + a[0] : a[0]; return; }
        if (up === 'V') { y = rel ? y + a[0] : a[0]; return; }
        var nx = a[a.length - 2], ny = a[a.length - 1];
        x = rel ? x + nx : nx; y = rel ? y + ny : ny;
        if (up === 'M') { sx = x; sy = y; }
    });
    return out;
}
function pathStr(segs) {
    return segs.map(function (s) { return s.c + (s.a.length ? ' ' + s.a.map(fmtN).join(' ') : ''); }).join(' ');
}
/* (a and b interpolated at p; null: they do not match) */
function pathLerp(a, b, p, addMode) {
    if (!a || !b || a.length !== b.length) return null;
    var pa = pathPoints(a), out = [];
    for (var i = 0; i < a.length; i++) {
        var sa = a[i], sb = b[i];
        if (sa.c.toUpperCase() !== sb.c.toUpperCase()) return null;
        if (sa.c !== sb.c) sa = toggleSeg(sa, pa[i][0], pa[i][1]);
        var args = sa.a.map(function (v, k) {
            if (sb.c.toUpperCase() === 'A' && (k === 3 || k === 4)) return addMode ? sb.a[k] : (p < 0.5 ? v : sb.a[k]);
            return addMode ? v * addMode + sb.a[k] : v + (sb.a[k] - v) * p;
        });
        out.push({ c: sb.c, a: args });
    }
    return out;
}

/* ---- the attribute or property an animation sets ---- */
function isCssProp(name) {
    if (!name || /^(transform|d|x|y|width|height|cx|cy|r|rx|ry)$/.test(name)) return name === 'd' || /^(x|y|width|height|cx|cy|r|rx|ry)$/.test(name);
    try { return !!(global.CSS && global.CSS.supports && global.CSS.supports(name, 'inherit')); } catch (e) { return false; }
}
function kindOf(el, name, target) {
    var at = (attr(el, 'attributeType') || 'auto').trim();
    var css = at !== 'XML' && isCssProp(name);
    /* (geometry properties of the elements that have them: CSS too) */
    if (/^(x|y|width|height)$/.test(name) && !/^(rect|image|foreignObject|svg|use|mask|pattern|filter)$/.test(target.localName)) css = false;
    if (/^(cx|cy|r)$/.test(name) && !/^(circle|ellipse|radialGradient)$/.test(target.localName)) css = false;
    if (/^(rx|ry)$/.test(name) && !/^(rect|ellipse)$/.test(target.localName)) css = false;
    if (name === 'd' && target.localName !== 'path') css = false;
    if (/^(cx|cy|r)$/.test(name) && target.localName === 'radialGradient') css = false;
    return css ? 'css' : 'attr';
}
var LEN_PROP = /^(x|y|width|height|cx|cy|r|rx|ry|stroke-width|stroke-dashoffset|font-size|letter-spacing|word-spacing|baseline-shift)$/;
/* (a value as the type it is animated as: { t: 'num' | 'color' | 'path' | 'str', ... }) */
function typed(name, v, kind, target) {
    if (v === null || v === undefined) return null;
    v = String(v).trim();
    if (name === 'd') {
        var pw = /^path\(\s*(["'])([^]*)\1\s*\)$/.exec(v);
        if (pw) v = pw[2];
        if (v === 'none') v = '';
        var ps = parsePath(v);
        return ps ? { t: 'path', p: ps } : { t: 'str', s: v };
    }
    if (v === 'inherit' && kind === 'css' && target && target.parentElement) v = String(global.getComputedStyle(target.parentElement).getPropertyValue(name)).trim();
    /* (a length in absolute units: in user units) */
    var lu = /^([-+]?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?)(px|pt|pc|in|cm|mm)$/.exec(v);
    if (lu && (kind !== 'css' || LEN_PROP.test(name))) v = fmtN(+lu[1] * { px: 1, pt: 4 / 3, pc: 16, in: 96, cm: 96 / 2.54, mm: 96 / 25.4 }[lu[2]]) + (kind === 'css' ? 'px' : '');
    if (COLOR_PROPS.test(name) || name === 'color') {
        var c = colorOf(v, target);
        if (c) return { t: 'color', c: c };
        return { t: 'str', s: v };
    }
    var tk = tok(v);
    if (tk.nums.length && !/^(class|href|visibility|display|preserveAspectRatio|xlink:href)$/.test(name)) {
        if (kind === 'css' && LEN_PROP.test(name) && tk.nums.length === 1 && tk.parts[1].trim() === '' && tk.parts[0].trim() === '') { tk = tok(v + 'px'); }
        return { t: 'num', k: tk, n: tk.nums };
    }
    return { t: 'str', s: v };
}
function str(v) {
    if (!v) return '';
    if (v.t === 'num') return untok(v.k, v.n);
    if (v.t === 'color') return colorStr(v.c);
    if (v.t === 'path') return pathStr(v.p);
    return v.s;
}
function lerp(a, b, p) {
    if (!a) return b;
    if (!b) return a;
    if (a.t === 'num' && b.t === 'num' && a.k.key === b.k.key) return { t: 'num', k: b.k, n: a.n.map(function (x, i) { return x + (b.n[i] - x) * p; }) };
    if (a.t === 'color' && b.t === 'color') return { t: 'color', c: a.c.map(function (x, i) { return x + (b.c[i] - x) * p; }) };
    if (a.t === 'path' && b.t === 'path') { var r = pathLerp(a.p, b.p, p, 0); if (r) return { t: 'path', p: r }; }
    return p < 0.5 ? a : b;
}
function addV(a, b, times) {
    times = times === undefined ? 1 : times;
    if (!a) return b;
    if (!b) return a;
    if (a.t === 'num' && b.t === 'num' && a.k.key === b.k.key) return { t: 'num', k: b.k, n: a.n.map(function (x, i) { return x * times + b.n[i]; }) };
    if (a.t === 'num' && b.t === 'num' && a.n.length === 1 && b.n.length === 1) return { t: 'num', k: b.k, n: [a.n[0] * times + b.n[0]] };
    if (a.t === 'color' && b.t === 'color') return { t: 'color', c: a.c.map(function (x, i) { return i === 3 ? Math.min(1, b.c[3]) : x * times + b.c[i]; }) };
    if (a.t === 'path' && b.t === 'path') { var r = pathLerp(a.p, b.p, 0, times); if (r) return { t: 'path', p: r }; return a; }
    return b;
}
function dist(a, b) {
    if (!a || !b) return 0;
    if (a.t === 'num' && b.t === 'num' && a.n.length === b.n.length) { var s = 0; a.n.forEach(function (x, i) { s += (b.n[i] - x) * (b.n[i] - x); }); return Math.sqrt(s); }
    if (a.t === 'color' && b.t === 'color') { var c = 0; for (var i = 0; i < 3; i++) c += (b.c[i] - a.c[i]) * (b.c[i] - a.c[i]); return Math.sqrt(c); }
    return 0;
}
function interpolable(v) { return v && v.t !== 'str'; }

/* ---- animateTransform's values: "type(a b c)" ---- */
function transformVal(type, v) {
    var n = String(v || '').trim().split(/[\s,]+/).filter(Boolean).map(Number);
    if (n.some(function (x) { return !isFinite(x); })) return null;
    if (type === 'translate') { if (!n.length) return null; if (n.length === 1) n.push(0); n = n.slice(0, 2); }
    else if (type === 'scale') { if (!n.length) return null; if (n.length === 1) n.push(n[0]); n = n.slice(0, 2); }
    else if (type === 'rotate') { if (!n.length) return null; if (n.length === 2) n.push(0); n = n.length >= 3 ? n.slice(0, 3) : [n[0], 0, 0]; }
    else if (type === 'skewX' || type === 'skewY') { if (!n.length) return null; n = n.slice(0, 1); }
    else return null;
    return { t: 'xf', type: type, n: n };
}
function xfStr(v) { return v.type + '(' + v.n.map(fmtN).join(' ') + ')'; }

/* ---- the values an animation goes through ---- */
function splitValues(s) { return String(s).split(';').map(function (x) { return x.trim(); }).filter(function (x, i, a) { return x !== '' || i < a.length - 1; }); }
function parseKeySplines(s, n) {
    if (s === null) return null;
    var parts = String(s).split(';').map(function (x) { return x.trim(); });
    if (parts[parts.length - 1] === '') parts.pop();
    var out = parts.map(function (p) { var v = p.split(/[\s,]+/).filter(Boolean).map(Number); return v.length === 4 && v.every(function (x) { return isFinite(x) && x >= 0 && x <= 1; }) ? v : null; });
    if (out.some(function (x) { return !x; }) || out.length !== n) return 'bad';
    return out;
}
function bezier(sp, x) {
    var x1 = sp[0], y1 = sp[1], x2 = sp[2], y2 = sp[3];
    var bx = function (t) { var u = 1 - t; return 3 * u * u * t * x1 + 3 * u * t * t * x2 + t * t * t; };
    var by = function (t) { var u = 1 - t; return 3 * u * u * t * y1 + 3 * u * t * t * y2 + t * t * t; };
    var lo = 0, hi = 1, t = x;
    for (var i = 0; i < 60; i++) { t = (lo + hi) / 2; if (bx(t) < x) lo = t; else hi = t; }
    return by(t);
}
/* (where in values[] simple progress frac falls: { i, p } or { i } for discrete) */
function locate(el, frac, vals, calc, pacedDists) {
    var n = vals.length;
    var kt = attr(el, 'keyTimes');
    var times = null;
    if (kt !== null && calc !== 'paced') {
        var ps = String(kt).split(';').map(function (x) { return x.trim(); });
        if (ps[ps.length - 1] === '') ps.pop();
        times = ps.map(Number);
        if (times.length !== n || times.some(function (x, i) { return !isFinite(x) || x < 0 || x > 1 || (i && x < times[i - 1]); })) return null;
        if (times[0] !== 0) return null;
        if (calc !== 'discrete' && times[n - 1] !== 1) return null;
    }
    if (calc === 'discrete') {
        if (times) { var k = 0; for (var i = 0; i < n; i++) if (times[i] <= frac) k = i; return { i: k }; }
        return { i: Math.min(n - 1, Math.floor(frac * n)) };
    }
    if (n === 1) return { i: 0, p: 0 };
    if (calc === 'paced' && pacedDists) {
        var tot = pacedDists.reduce(function (a, b) { return a + b; }, 0);
        if (tot > 0) {
            var want = frac * tot, acc = 0;
            for (var j = 0; j < n - 1; j++) {
                if (want <= acc + pacedDists[j] || j === n - 2) return { i: j, p: pacedDists[j] ? Math.min(1, (want - acc) / pacedDists[j]) : 1 };
                acc += pacedDists[j];
            }
        }
        times = null;
    }
    if (!times) times = vals.map(function (v, i) { return i / (n - 1); });
    if (frac >= 1) return { i: n - 2, p: 1 };
    for (var s = 0; s < n - 1; s++) {
        if (frac < times[s + 1]) {
            var span = times[s + 1] - times[s];
            return { i: s, p: span > 0 ? (frac - times[s]) / span : 1 };
        }
    }
    return { i: n - 2, p: 1 };
}

/* ---- one animation's contribution at its state: { value, additive } or null ---- */
function contribution(el, stt, ctx) {
    var name = ctx.name, ln = el.localName;
    var calcDflt = ln === 'animateMotion' ? 'paced' : 'linear';
    var calc = (attr(el, 'calcMode') || calcDflt).trim();
    if (!/^(discrete|linear|paced|spline)$/.test(calc)) calc = calcDflt;
    var parse = ln === 'animateTransform' ? function (v) { return transformVal(ctx.xfType, v); } : function (v) { return typed(name, v, ctx.kind, ctx.target); };
    if (ln === 'set') {
        var to = attr(el, 'to');
        if (to === null) return null;
        return { value: parse(to), additive: false, raw: to };
    }
    var vs = attr(el, 'values'), from = attr(el, 'from'), to2 = attr(el, 'to'), by = attr(el, 'by');
    var list, isTo = false, isBy = false;
    if (vs !== null) {
        list = splitValues(vs).map(parse);
        if (!list.length || list.some(function (x) { return !x; })) return null;
    } else if (to2 !== null) {
        if (from !== null) list = [parse(from), parse(to2)];
        else { isTo = true; list = [ctx.base(), parse(to2)]; }
    } else if (by !== null) {
        var bv = parse(by);
        if (!bv || (bv.t === 'str')) return null;
        if (from !== null) { var fv = parse(from); list = [fv, addV(fv, bv)]; }
        else { isBy = true; list = [zeroOf(bv), bv]; }
    } else return null;
    if (list.some(function (x) { return !x; })) {
        if (!isTo) return null;
    }
    /* (an attribute's values of more than one type, a number and a string: invalid) */
    if (ctx.kind === 'attr' && list.some(function (x) { return x && x.t === 'num'; }) && list.some(function (x) { return x && x.t === 'str'; })) return null;
    var allInterp = list.every(function (x) { return x && (x.t === 'xf' || interpolable(x)); });
    if (!allInterp && calc !== 'discrete') calc = 'discrete';
    var spl = null;
    if (calc === 'spline') {
        spl = parseKeySplines(attr(el, 'keySplines'), list.length - 1);
        if (spl === 'bad' || !spl) return null;
    }
    var dists = null;
    if (calc === 'paced') {
        dists = [];
        for (var i = 0; i < list.length - 1; i++) dists.push(list[i].t === 'xf' ? xfDist(list[i], list[i + 1]) : dist(list[i], list[i + 1]));
    }
    var frac = stt.frac;
    /* (a to animation over an indefinite simple duration: stays at its start) */
    var loc = locate(el, frac, list, calc, dists);
    if (!loc) return null;
    var v;
    if (calc === 'discrete') v = list[loc.i];
    else {
        var p = loc.p;
        if (spl) p = bezier(spl[loc.i], p);
        var a = list[loc.i], b = list[loc.i + 1];
        v = a.t === 'xf' ? xfLerp(a, b, p) : lerp(a, b, p);
    }
    var additive = (attr(el, 'additive') || 'replace').trim() === 'sum' || isBy;
    if (isTo) additive = false;
    /* (accumulate: each repeat adds the last value) */
    if ((attr(el, 'accumulate') || 'none').trim() === 'sum' && !isTo && stt.iter > 0) {
        var last = list[list.length - 1];
        v = v.t === 'xf' ? xfAdd(last, v, stt.iter) : addV(last, v, stt.iter);
    }
    return { value: v, additive: additive };
}
function zeroOf(v) {
    if (v.t === 'num') return { t: 'num', k: v.k, n: v.n.map(function () { return 0; }) };
    if (v.t === 'color') return { t: 'color', c: [0, 0, 0, v.c[3]] };
    if (v.t === 'xf') return { t: 'xf', type: v.type, n: v.n.map(function (x, i) { return v.type === 'scale' ? 0 : 0; }) };
    if (v.t === 'path') return { t: 'path', p: v.p.map(function (s) { return { c: s.c, a: s.a.map(function () { return 0; }) }; }) };
    return v;
}
function xfLerp(a, b, p) {
    if (!a || !b || a.type !== b.type) return p < 0.5 ? a : b;
    return { t: 'xf', type: b.type, n: b.n.map(function (x, i) { var y = a.n[i] || 0; return y + (x - y) * p; }) };
}
function xfAdd(a, b, times) { return { t: 'xf', type: b.type, n: b.n.map(function (x, i) { return (a.n[i] || 0) * times + x; }) }; }
function xfDist(a, b) {
    if (!a || !b) return 0;
    if (a.type === 'rotate') return Math.abs(b.n[0] - a.n[0]);
    var s = 0; for (var i = 0; i < a.n.length; i++) s += (b.n[i] - a.n[i]) * (b.n[i] - a.n[i]);
    return Math.sqrt(s);
}

/* ---- animateMotion ---- */
function motionPath(el) {
    for (var c = el.firstElementChild; c; c = c.nextElementSibling) {
        if (c.localName === 'mpath' && c.namespaceURI === SVGNS) {
            var h = hrefOf(c), m = h && /^\s*#(.+?)\s*$/.exec(h), p = m && byId(el, m[1]);
            if (p && typeof p.getPointAtLength === 'function') return { el: p };
            return null;
        }
    }
    var d = attr(el, 'path');
    if (d !== null) return parsePath(d) ? { d: d } : null;
    return undefined;
}
var mprobe = null;
function pathElOf(mp) {
    if (mp.el) return mp.el;
    if (!mprobe) mprobe = global.document.createElementNS(SVGNS, 'path');
    mprobe.setAttribute('d', mp.d);
    return mprobe;
}
function motionAt(el, stt) {
    var frac = stt.frac;
    var mp = motionPath(el);
    var rotate = (attr(el, 'rotate') || '0').trim();
    var pt, ang = 0;
    if (mp === null) return null;
    if (mp) {
        var pe = pathElOf(mp), L;
        try { L = pe.getTotalLength(); } catch (e) { return null; }
        var dstr = mp.el ? (mp.el.localName === 'path' ? mp.el.getAttribute('d') : null) : mp.d;
        var segs0 = dstr !== null ? parsePath(dstr) : null;
        var kp = attr(el, 'keyPoints'), at = frac;
        if (kp !== null) {
            var pts = String(kp).split(';').map(function (x) { return x.trim(); });
            if (pts[pts.length - 1] === '') pts.pop();
            var pv = pts.map(Number);
            if (pv.some(function (x) { return !isFinite(x) || x < 0 || x > 1; })) return null;
            var calc0 = (attr(el, 'calcMode') || 'paced').trim();
            var loc = locate(el, frac, pv, calc0 === 'paced' ? 'linear' : calc0, null);
            if (!loc) return null;
            at = calc0 === 'discrete' ? pv[loc.i] : pv[loc.i] + (pv[loc.i + 1] - pv[loc.i]) * loc.p;
        } else {
            var calc1 = (attr(el, 'calcMode') || 'paced').trim();
            if (calc1 === 'discrete' && segs0 && segs0.length) {
                /* (the path's vertices: each segment's end, by the length up to it) */
                var lens = [];
                if (!mprobe) mprobe = global.document.createElementNS(SVGNS, 'path');
                for (var k = 0; k < segs0.length; k++) {
                    if (k > 0 && segs0[k].c.toUpperCase() === 'M') continue;
                    mprobe.setAttribute('d', pathStr(segs0.slice(0, k + 1)));
                    var lk = 0;
                    try { lk = mprobe.getTotalLength(); } catch (e) { }
                    lens.push(lk);
                }
                var nv = lens.length, kt1 = attr(el, 'keyTimes'), vi;
                var loc1 = locate(el, frac, lens, 'discrete', null);
                vi = loc1 ? loc1.i : Math.min(nv - 1, Math.floor(frac * nv));
                void kt1;
                at = L > 0 ? lens[vi] / L : 0;
            }
        }
        if (!(L > 0) && segs0 && segs0.length) {
            /* (no length: its first point) */
            pt = [segs0[0].a[0] || 0, segs0[0].a[1] || 0];
            return { x: pt[0], y: pt[1], a: /^auto/.test(rotate) ? (rotate === 'auto-reverse' ? 180 : 0) : (parseFloat(rotate) || 0), additive: (attr(el, 'additive') || 'replace').trim() === 'sum' };
        }
        var p0 = pe.getPointAtLength(at * L);
        pt = [p0.x, p0.y];
        if (rotate !== '0') {
            var e1 = Math.min(L, at * L + 0.01), e0 = Math.max(0, at * L - 0.01);
            var a1 = pe.getPointAtLength(e1), a0 = pe.getPointAtLength(e0);
            ang = Math.atan2(a1.y - a0.y, a1.x - a0.x) * 180 / Math.PI;
        }
    } else {
        /* (values, from/to/by: points) */
        var ctx = { name: 'motion', kind: 'attr', target: targetOf(el), base: function () { return { t: 'num', k: tok('0,0'), n: [0, 0] }; } };
        var savedParse = typed;
        var c = contributionPoints(el, stt);
        if (!c) return null;
        void ctx; void savedParse;
        pt = c.pt;
        ang = c.ang;
    }
    if (rotate === 'auto') { }
    else if (rotate === 'auto-reverse') ang += 180;
    else { var rv = parseFloat(rotate); ang = isFinite(rv) ? rv : 0; }
    return { x: pt[0], y: pt[1], a: ang, additive: (attr(el, 'additive') || 'replace').trim() === 'sum' };
}
function pointVal(s) {
    var n = String(s).trim().split(/[\s,]+/).filter(Boolean).map(Number);
    return n.length === 2 && n.every(isFinite) ? n : null;
}
function contributionPoints(el, stt) {
    var vs = attr(el, 'values'), from = attr(el, 'from'), to = attr(el, 'to'), by = attr(el, 'by'), list;
    if (vs !== null) list = splitValues(vs).map(pointVal);
    else if (to !== null) list = [from !== null ? pointVal(from) : [0, 0], pointVal(to)];
    else if (by !== null) { var f = from !== null ? pointVal(from) : [0, 0], b = pointVal(by); list = [f, b && f ? [f[0] + b[0], f[1] + b[1]] : null]; }
    else return null;
    if (!list.length || list.some(function (x) { return !x; })) return null;
    var calc = (attr(el, 'calcMode') || 'paced').trim();
    var dists = [];
    for (var i = 0; i < list.length - 1; i++) dists.push(Math.hypot(list[i + 1][0] - list[i][0], list[i + 1][1] - list[i][1]));
    var loc = locate(el, stt.frac, list, calc, dists);
    if (!loc) return null;
    var pt, ang = 0;
    if (calc === 'discrete' || list.length === 1) pt = list[loc.i];
    else {
        var a = list[loc.i], b = list[loc.i + 1];
        pt = [a[0] + (b[0] - a[0]) * loc.p, a[1] + (b[1] - a[1]) * loc.p];
        ang = Math.atan2(b[1] - a[1], b[0] - a[0]) * 180 / Math.PI;
    }
    if ((attr(el, 'accumulate') || 'none').trim() === 'sum' && stt.iter > 0) {
        var last = list[list.length - 1];
        pt = [pt[0] + last[0] * stt.iter, pt[1] + last[1] * stt.iter];
    }
    return { pt: pt, ang: ang };
}

/* ---- SVG transform syntax as CSS ---- */
function svgTransformToCss(s) {
    var out = [];
    String(s || '').replace(/(matrix|translate|scale|rotate|skewX|skewY)\s*\(([^)]*)\)/g, function (all, fn, args) {
        var n = args.trim().split(/[\s,]+/).filter(Boolean).map(Number);
        if (fn === 'translate') out.push('translate(' + fmtN(n[0] || 0) + 'px, ' + fmtN(n[1] || 0) + 'px)');
        else if (fn === 'scale') out.push('scale(' + fmtN(n[0]) + ', ' + fmtN(n.length > 1 ? n[1] : n[0]) + ')');
        else if (fn === 'rotate') {
            if (n.length >= 3) out.push('translate(' + fmtN(n[1]) + 'px, ' + fmtN(n[2]) + 'px) rotate(' + fmtN(n[0]) + 'deg) translate(' + fmtN(-n[1]) + 'px, ' + fmtN(-n[2]) + 'px)');
            else out.push('rotate(' + fmtN(n[0] || 0) + 'deg)');
        }
        else if (fn === 'skewX' || fn === 'skewY') out.push(fn + '(' + fmtN(n[0] || 0) + 'deg)');
        else if (fn === 'matrix' && n.length === 6) out.push('matrix(' + n.map(fmtN).join(', ') + ')');
        return all;
    });
    return out.join(' ');
}

/* ---- sampling a document's animations ---- */
var styled = new Set(), valued = new Set();
var sampling = false;
function animsOf(root) {
    return Array.prototype.filter.call(root.querySelectorAll(ANIM_SEL), function (a) { return a.namespaceURI === SVGNS; });
}
function sampleRoot(root) {
    if (sampling) return;
    sampling = true;
    try { sampleRoot_(root); } finally { sampling = false; }
}
function sampleRoot_(root) {
    var t = timeOf(timeline(root));
    var anims = animsOf(root);
    ivCache = new Map();
    /* (each target's and name's animations, in priority order: begin, then document order) */
    var groups = new Map(), order = [];
    var events = [];
    anims.forEach(function (el, docIdx) {
        var target = targetOf(el);
        var stt = target ? stateAt(el, t) : null;
        trackEvents(el, stt, t, events);
        if (!target || !stt || (!stt.active && !stt.frozen)) return;
        if (!target.isConnected || target.namespaceURI !== SVGNS && el.localName !== 'set' && el.localName !== 'animate') return;
        var name = el.localName === 'animateMotion' ? '#motion' : el.localName === 'animateTransform' ? (attr(el, 'attributeName') || 'transform').trim() : (attr(el, 'attributeName') || '').trim();
        if (!name) return;
        name = name.replace(/^xlink:/, 'xlink:');
        var key = name;
        var g = groups.get(target);
        if (!g) { g = new Map(); groups.set(target, g); order.push(target); }
        var list = g.get(key);
        if (!list) { list = []; g.set(key, list); }
        list.push({ el: el, stt: stt, begin: stt.iv.b, idx: docIdx });
    });
    ivCache = null;
    var newStyled = new Set(), newValued = new Set();
    var css = new Map(), vals = new Map();
    /* (base values of CSS properties: without SMIL's own declarations) */
    var cleared = false;
    var baseCss = function (target, prop) {
        if (!cleared) { styled.forEach(function (el) { setStyle(el, null, 6); }); cleared = true; }
        var v = global.getComputedStyle(target).getPropertyValue(prop);
        return v;
    };
    order.forEach(function (target) {
        groups.get(target).forEach(function (list, name) {
            list.sort(function (a, b) { return a.begin - b.begin || a.idx - b.idx; });
            if (name === '#motion') {
                var mx = 0, my = 0, ma = 0, any = false;
                list.forEach(function (e) {
                    var m = motionAt(e.el, e.stt);
                    if (!m) return;
                    if (m.additive && any) { mx += m.x; my += m.y; ma += m.a; } else { mx = m.x; my = m.y; ma = m.a; }
                    any = true;
                });
                if (any) {
                    var cur = css.get(target) || {};
                    cur.__motion = 'translate(' + fmtN(mx) + 'px, ' + fmtN(my) + 'px)' + (ma ? ' rotate(' + fmtN(ma) + 'deg)' : '');
                    css.set(target, cur);
                    var mv = vals.get(target) || {};
                    mv.__motion = 'translate(' + fmtN(mx) + ' ' + fmtN(my) + ')' + (ma ? ' rotate(' + fmtN(ma) + ')' : '');
                    vals.set(target, mv);
                }
                return;
            }
            var first = list[0].el;
            var kind = first.localName === 'animateTransform' ? 'xf' : kindOf(first, name, target);
            var baseRaw = null, baseGot = false;
            var getBase = function () {
                if (!baseGot) { baseGot = true; baseRaw = kind === 'css' ? baseCss(target, name) : target.getAttribute(name); }
                return baseRaw;
            };
            var under = null, underSet = false;
            list.forEach(function (e) {
                var ctx = { name: name, kind: kind === 'xf' ? 'attr' : kind, target: target, xfType: (attr(e.el, 'type') || 'translate').trim(),
                            base: function () {
                                if (underSet) return under && under.t === 'xfl' ? null : under;
                                var b = getBase();
                                return kind === 'xf' ? null : typed(name, b === null || b === '' ? (kind === 'css' ? '' : '0') : b, kind, target);
                            } };
                var c = contribution(e.el, e.stt, ctx);
                if (!c || !c.value) return;
                if (kind === 'xf') {
                    /* (a transform list: replace or append) */
                    var s = xfStr(c.value);
                    if (c.additive) {
                        var u = underSet ? under.s : (getBase() || '');
                        under = { t: 'xfl', s: (u ? u + ' ' : '') + s };
                    } else under = { t: 'xfl', s: s };
                    underSet = true;
                    return;
                }
                if (c.additive) {
                    var bu = underSet ? under : typed(name, getBase() === null || getBase() === '' ? '0' : getBase(), kind, target);
                    under = addV(bu, c.value, 1);
                } else under = c.value;
                underSet = true;
            });
            if (!underSet || !under) return;
            var text = under.t === 'xfl' ? under.s : str(under);
            if (kind === 'css') {
                var cur2 = css.get(target) || {};
                cur2[name] = name === 'd' && under.t === 'path' ? (text ? 'path("' + text + '")' : 'none') : text;
                css.set(target, cur2);
            }
            if (kind !== 'css' || /^(x|y|width|height|cx|cy|r|rx|ry|d)$/.test(name)) {
                var cv = vals.get(target) || {};
                cv[name] = kind === 'css' && /^[-+\d.e]+px$/.test(text) ? text.slice(0, -2) : text;
                vals.set(target, cv);
            }
            if (kind === 'xf' && name === 'transform') {
                var cur3 = css.get(target) || {};
                cur3.__xf = svgTransformToCss(text);
                css.set(target, cur3);
            }
        });
    });
    /* (apply: SMIL declarations, animVal values) */
    css.forEach(function (decls, target) {
        var parts = [];
        Object.keys(decls).forEach(function (k) { if (k[0] !== '_') parts.push(k + ': ' + decls[k]); });
        if (decls.__motion || decls.__xf) {
            var own = decls.__xf !== undefined ? decls.__xf : svgTransformToCss(target.getAttribute('transform'));
            parts.push('transform: ' + ((decls.__motion || '') + ' ' + (own || '')).trim());
        }
        setStyle(target, parts.join('; '), 6);
        newStyled.add(target);
    });
    styled.forEach(function (el) { if (!newStyled.has(el)) setStyle(el, null, 6); });
    styled = newStyled;
    if (SMILV) {
        valued.forEach(function (el) { if (!vals.has(el)) SMILV.delete(el); });
        vals.forEach(function (v, el) { SMILV.set(el, v); newValued.add(el); });
        valued = newValued;
    }
    events.forEach(function (f) { f(); });
}

/* ---- events: beginEvent, endEvent, repeatEvent; event-based begins and ends ---- */
function TimeEvent(type, init) {
    if (!new.target) throw TE("Failed to construct 'TimeEvent': Please use the 'new' operator.");
    var e = Reflect.construct(global.Event, [type, init], new.target);
    TED.set(e, { detail: init && init.detail ? init.detail | 0 : 0, view: init && init.view || null });
    return e;
}
var TED = new WeakMap();
TimeEvent.prototype = Object.create(global.Event.prototype);
Object.setPrototypeOf(TimeEvent, global.Event);
Object.defineProperty(TimeEvent.prototype, 'constructor', { value: TimeEvent, writable: true, configurable: true });
Object.defineProperty(TimeEvent.prototype, Symbol.toStringTag, { value: 'TimeEvent', configurable: true });
['detail', 'view'].forEach(function (k) {
    Object.defineProperty(TimeEvent.prototype, k, { enumerable: true, configurable: true, get: Object.defineProperty(function () { var d = TED.get(this); if (!d) throw TE('Illegal invocation'); return d[k]; }, 'name', { value: 'get ' + k }) });
});
Object.defineProperty(TimeEvent.prototype, 'initTimeEvent', { writable: true, configurable: true, enumerable: true, value: function initTimeEvent(type, view, detail) {
    var d = TED.get(this);
    if (!d) throw TE('Illegal invocation');
    this.initEvent(type, false, false);
    d.view = view || null; d.detail = detail | 0;
} });
if (typeof global.TimeEvent !== 'function') Object.defineProperty(global, 'TimeEvent', { value: TimeEvent, writable: true, configurable: true });
function fire(el, type, detail) {
    var e = new TimeEvent(type, { detail: detail || 0, view: global });
    if (global.__cyberDispatchTrusted) global.__cyberDispatchTrusted(el, e); else el.dispatchEvent(e);
}
function trackEvents(el, stt, t, out) {
    var s = stateOf(el);
    var cur = stt && stt.active ? { idx: stt.idx, iter: stt.iter } : null;
    var last = s.last;
    s.last = cur;
    listenFor(el);
    if (!s.seen) { s.seen = true; if (!cur) return; }
    if (cur && (!last || last.idx !== cur.idx)) {
        if (last) out.push(function () { fire(el, 'endEvent', 0); });
        out.push(function () { fire(el, 'beginEvent', 0); });
    } else if (cur && last && cur.iter > last.iter) {
        var it = cur.iter;
        out.push(function () { fire(el, 'repeatEvent', it); });
    } else if (!cur && last) out.push(function () { fire(el, 'endEvent', 0); });
}
/* (listeners for its event-based begins and ends) */
function listenFor(el) {
    var s = stateOf(el);
    ['begin', 'end'].forEach(function (which) {
        var list = parseTimeList(attr(el, which)) || [];
        list.forEach(function (it) {
            if (it.type !== 'event') return;
            var src = it.id ? byId(el, it.id) : targetOf(el);
            if (!src) return;
            var key = which + '|' + (it.id || '') + '|' + it.name + '|' + it.off;
            var have = s.listening[key];
            if (have && have.src === src) return;
            if (have) have.src.removeEventListener(have.type, have.fn);
            var evt = it.name === 'focus' ? 'focusin' : it.name === 'blur' ? 'focusout' : it.name;
            var fn = function () {
                var root = rootOf(el);
                if (!root) return;
                var tt = timeOf(timeline(root)) + it.off;
                (which === 'begin' ? s.dynBegin : s.dynEnd).push(tt);
                scheduleSample(root);
                if (!timeline(root).paused) startFrames();
            };
            src.addEventListener(evt, fn);
            s.listening[key] = { src: src, type: evt, fn: fn };
        });
    });
}

/* ---- running: frames while a timeline is not paused ---- */
var pendingRoots = new Set(), frameQueued = false;
function scheduleSample(root) {
    pendingRoots.add(root);
    if (frameQueued) return;
    frameQueued = true;
    Promise.resolve().then(function () {
        frameQueued = false;
        var rs = Array.from(pendingRoots);
        pendingRoots.clear();
        rs.forEach(function (r) { if (r.isConnected) sampleRoot(r); });
    });
}
var running = false;
function tick() {
    running = false;
    var any = false;
    var d = global.document;
    if (!d) return;
    var roots = new Set();
    animsOf(d).forEach(function (a) { var r = rootOf(a); if (r) roots.add(r); });
    roots.forEach(function (r) {
        var tl = timeline(r);
        sampleRoot(r);
        if (!tl.paused && hasFuture(r, timeOf(tl))) any = true;
    });
    if (any) startFrames();
}
/* (whether anything there may still change) */
function hasFuture(root, t) {
    var anims = animsOf(root);
    ivCache = new Map();
    var r = anims.some(function (el) {
        var ivs = intervals(el, 0);
        if (!ivs.length) return /(^|;)\s*[A-Za-z]/.test(attr(el, 'begin') || '') && false;
        var last = ivs[ivs.length - 1];
        return last.e > t || ivs.some(function (iv) { return iv.b > t; });
    });
    ivCache = null;
    return r;
}
function startFrames() {
    if (running) return;
    running = true;
    var raf = global.requestAnimationFrame;
    if (typeof raf === 'function') raf.call(global, tick); else global.setTimeout(tick, 16);
}
function activate() {
    var d = global.document;
    if (!d || !d.querySelector(ANIM_SEL)) return;
    /* (event-based begins and ends: listening from the start) */
    animsOf(d).forEach(listenFor);
    startFrames();
}
global.document.addEventListener('DOMContentLoaded', activate);
global.addEventListener('load', function () { if (loadTime === null) loadTime = now(); activate(); });
loadTime = null;

/* ---- SVGSVGElement's timeline methods ---- */
var SP = global.SVGSVGElement.prototype;
function def(P, name, len, fn) {
    Object.defineProperty(fn, 'name', { value: name });
    Object.defineProperty(fn, 'length', { value: len });
    Object.defineProperty(P, name, { value: fn, writable: true, enumerable: true, configurable: true });
}
function svgThis(o, what) { if (!(o instanceof global.SVGSVGElement)) throw TE("Failed to execute '" + what + "' on 'SVGSVGElement': Illegal invocation"); return rootOf(o) || o; }
def(SP, 'pauseAnimations', 0, function () {
    var r = svgThis(this, 'pauseAnimations'), tl = timeline(r);
    if (!tl.paused) { tl.pausedAt = timeOf(tl); tl.paused = true; }
    sampleRoot(r);
});
def(SP, 'unpauseAnimations', 0, function () {
    var r = svgThis(this, 'unpauseAnimations'), tl = timeline(r);
    if (tl.paused) { tl.start = now() - tl.pausedAt; tl.paused = false; }
    startFrames();
});
def(SP, 'animationsPaused', 0, function () { return timeline(svgThis(this, 'animationsPaused')).paused; });
def(SP, 'getCurrentTime', 0, function () { return timeOf(timeline(svgThis(this, 'getCurrentTime'))); });
def(SP, 'setCurrentTime', 1, function (s) {
    if (!arguments.length) throw TE("Failed to execute 'setCurrentTime' on 'SVGSVGElement': 1 argument required, but only 0 present.");
    var r = svgThis(this, 'setCurrentTime'), tl = timeline(r);
    var v = +s;
    if (!isFinite(v)) throw TE("Failed to execute 'setCurrentTime' on 'SVGSVGElement': The provided float value is non-finite.");
    if (v < 0) v = 0;
    if (tl.paused) tl.pausedAt = v; else tl.start = now() - v;
    sampleRoot(r);
    if (!tl.paused) startFrames();
});

/* ---- SVGAnimationElement ---- */
var AP = global.SVGAnimationElement.prototype;
function animThis(o, what) { if (!(o instanceof global.SVGAnimationElement)) throw TE("Failed to execute '" + what + "' on 'SVGAnimationElement': Illegal invocation"); return o; }
Object.defineProperty(AP, 'targetElement', { enumerable: true, configurable: true, get: Object.defineProperty(function () { return targetOf(animThis(this, 'targetElement')); }, 'name', { value: 'get targetElement' }) });
function docTime(el) { var r = rootOf(el); return r ? timeOf(timeline(r)) : 0; }
def(AP, 'getStartTime', 0, function () {
    var el = animThis(this, 'getStartTime'), t = docTime(el);
    ivCache = new Map();
    var ivs = intervals(el, 0);
    ivCache = null;
    var cur = null;
    for (var i = 0; i < ivs.length; i++) { if (ivs[i].b <= t) cur = ivs[i]; else { if (!cur || cur.e <= t) cur = ivs[i]; break; } }
    if (cur && cur.e <= t) cur = null;     /* (the last ended: none, frozen or not) */
    if (!cur) throw new DE("Failed to execute 'getStartTime' on 'SVGAnimationElement': No current interval.", 'InvalidStateError');
    return cur.b;
});
def(AP, 'getCurrentTime', 0, function () { return docTime(animThis(this, 'getCurrentTime')); });
def(AP, 'getSimpleDuration', 0, function () {
    var d = simpleDur(animThis(this, 'getSimpleDuration'));
    if (!isFinite(d)) throw new DE("Failed to execute 'getSimpleDuration' on 'SVGAnimationElement': The simple duration is not determined.", 'NotSupportedError');
    return d;
});
function later(el, which, off) {
    var s = stateOf(el), t = docTime(el) + off;
    (which === 'begin' ? s.dynBegin : s.dynEnd).push(t);
    var r = rootOf(el);
    if (r) { sampleRoot(r); if (!timeline(r).paused) startFrames(); }
}
def(AP, 'beginElement', 0, function () { later(animThis(this, 'beginElement'), 'begin', 0); });
def(AP, 'beginElementAt', 1, function (o) {
    if (!arguments.length) throw TE("Failed to execute 'beginElementAt' on 'SVGAnimationElement': 1 argument required, but only 0 present.");
    var v = +o; if (!isFinite(v)) throw TE("Failed to execute 'beginElementAt' on 'SVGAnimationElement': The provided float value is non-finite.");
    later(animThis(this, 'beginElementAt'), 'begin', v);
});
def(AP, 'endElement', 0, function () { later(animThis(this, 'endElement'), 'end', 0); });
def(AP, 'endElementAt', 1, function (o) {
    if (!arguments.length) throw TE("Failed to execute 'endElementAt' on 'SVGAnimationElement': 1 argument required, but only 0 present.");
    var v = +o; if (!isFinite(v)) throw TE("Failed to execute 'endElementAt' on 'SVGAnimationElement': The provided float value is non-finite.");
    later(animThis(this, 'endElementAt'), 'end', v);
});
['begin', 'end', 'repeat'].forEach(function (ty) {
    var key = Symbol('on' + ty);
    if (Object.getOwnPropertyDescriptor(AP, 'on' + ty)) return;
    var g = function () { return this[key] || null; }, st_ = function (f) {
        var old = this[key];
        if (old && old.__l) this.removeEventListener(ty + 'Event', old.__l);
        if (typeof f === 'function') {
            var self = this, l = function (e) { return f.call(self, e); };
            Object.defineProperty(f, '__l', { value: l, configurable: true });
            this[key] = f;
            this.addEventListener(ty + 'Event', l);
        } else this[key] = null;
    };
    Object.defineProperty(g, 'name', { value: 'get on' + ty });
    Object.defineProperty(st_, 'name', { value: 'set on' + ty });
    Object.defineProperty(AP, 'on' + ty, { get: g, set: st_, enumerable: true, configurable: true });
});
/* (SVGMPathElement.href, SVGAnimateTransformElement etc. exist already) */
})(typeof globalThis !== 'undefined' ? globalThis : this, typeof window !== 'undefined' ? window : undefined);
