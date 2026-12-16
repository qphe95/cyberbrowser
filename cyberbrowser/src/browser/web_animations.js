/*
 * web_animations.js - Web Animations (Level 1): Element.animate, Animation,
 * KeyframeEffect, DocumentTimeline and document.getAnimations, installed in
 * each realm by platform_api_install.  Called as fn(global, window).
 *
 * The timing model is here.  What an element's effects come to is a list of
 * declarations given to the engine (__cyberAnimStyle, browser/anim_api.c),
 * which the cascade takes after the element's inline style; the value of a
 * property between two keyframes is worked out from their text, number by
 * number (a value with something relative in it is first read back from
 * getComputedStyle).  The CSS animations and transitions the page's sheets
 * start are css_anim.c's.
 */
(function (global, window) {
    'use strict';
    var ELP = global.Element && global.Element.prototype;
    if (!ELP || !global.__cyberAnimStyle) return;
    var setStyle = global.__cyberAnimStyle, wake = global.__cyberAnimWake;
    function hide(o, name, value) { Object.defineProperty(o, name, { value: value, writable: true, configurable: true }); }
    function expose(name, value) { hide(global, name, value); }
    function noop() {}

    /* ---- easing ---- */
    function cubicBezier(x1, y1, x2, y2) {
        function at(a, b, t) { var u = 1 - t; return 3 * u * u * t * a + 3 * u * t * t * b + t * t * t; }
        /* (past the ends: the tangent at the end) */
        var startSlope = x1 > 0 ? y1 / x1 : !y1 && x2 > 0 ? y2 / x2 : 0;
        var endSlope = x2 < 1 ? (y2 - 1) / (x2 - 1) : x2 === 1 && x1 < 1 ? (y1 - 1) / (x1 - 1) : 0;
        return function (x) {
            if (x <= 0) return x * startSlope;
            if (x >= 1) return 1 + (x - 1) * endSlope;
            var lo = 0, hi = 1, t = x;
            for (var i = 0; i < 64; i++) {
                var v = at(x1, x2, t);
                if (Math.abs(v - x) < 1e-13) break;
                if (v < x) lo = t; else hi = t;
                t = (lo + hi) / 2;
            }
            return at(y1, y2, t);
        };
    }
    function stepsEasing(n, pos) {
        return function (x, before) {
            var cur = Math.floor(x * n);
            if (pos === 'start' || pos === 'jump-start' || pos === 'jump-both') cur++;
            if (before && Math.floor(x * n) === x * n) cur--;
            if (x >= 0 && cur < 0) cur = 0;
            var jumps = pos === 'jump-both' ? n + 1 : pos === 'jump-none' ? n - 1 : n;
            if (x <= 1 && cur > jumps) cur = jumps;
            return cur / jumps;
        };
    }
    function linearEasing(arg) {
        var pts = [];
        arg.split(',').forEach(function (part) {
            var nums = part.trim().split(/\s+/), y = parseFloat(nums[0]), xs = nums.slice(1).map(parseFloat);
            if (isNaN(y)) throw new TypeError('Invalid easing');
            if (!xs.length) pts.push({ y: y, x: null });
            xs.forEach(function (x) { pts.push({ y: y, x: x / 100 }); });
        });
        if (pts.length < 2) throw new TypeError('Invalid easing');
        if (pts[0].x === null) pts[0].x = 0;
        if (pts[pts.length - 1].x === null) pts[pts.length - 1].x = 1;
        for (var i = 1; i < pts.length; i++) {
            if (pts[i].x !== null) { if (pts[i].x < pts[i - 1].x) pts[i].x = pts[i - 1].x; continue; }
            var k = i;
            while (pts[k].x === null) k++;
            for (var j = i; j < k; j++) pts[j].x = pts[i - 1].x + (pts[k].x - pts[i - 1].x) * (j - i + 1) / (k - i + 1);
        }
        return function (x) {
            var i = 1;
            while (i < pts.length - 1 && x > pts[i].x) i++;
            var a = pts[i - 1], b = pts[i];
            return b.x === a.x ? b.y : a.y + (b.y - a.y) * (x - a.x) / (b.x - a.x);
        };
    }
    var NAMED = { linear: function (x) { return x; }, ease: cubicBezier(0.25, 0.1, 0.25, 1), 'ease-in': cubicBezier(0.42, 0, 1, 1),
                  'ease-out': cubicBezier(0, 0, 0.58, 1), 'ease-in-out': cubicBezier(0.42, 0, 0.58, 1),
                  'step-start': stepsEasing(1, 'start'), 'step-end': stepsEasing(1, 'end') };
    function parseEasing(text) {
        /* (CSS's: comments gone, escapes decoded) */
        var s = String(text).replace(/\/\*[\s\S]*?\*\//g, '').replace(/\\([0-9a-fA-F]{1,6})[ \t\n]?/g, function (q, h) { return String.fromCodePoint(parseInt(h, 16)); })
                .trim().toLowerCase(), m;
        if (s === 'step-start') return { text: 'steps(1, start)', fn: NAMED[s] || stepsEasing(1, 'start') };
        if (s === 'step-end') return { text: 'steps(1)', fn: NAMED[s] || stepsEasing(1, 'end') };
        if (Object.prototype.hasOwnProperty.call(NAMED, s)) return { text: s, fn: NAMED[s] };
        if ((m = /^cubic-bezier\(([^)]*)\)$/.exec(s))) {
            var v = m[1].split(',').map(Number);
            if (v.length !== 4 || v.some(isNaN) || v[0] < 0 || v[0] > 1 || v[2] < 0 || v[2] > 1) throw new TypeError("'" + text + "' is not a valid easing");
            return { text: 'cubic-bezier(' + v.join(', ') + ')', fn: cubicBezier(v[0], v[1], v[2], v[3]) };
        }
        if ((m = /^steps\(\s*(\d+)\s*(?:,\s*([a-z-]+)\s*)?\)$/.exec(s))) {
            var n = +m[1], pos = m[2] || 'end';
            if (['start', 'end', 'jump-start', 'jump-end', 'jump-both', 'jump-none'].indexOf(pos) < 0 || n < (pos === 'jump-none' ? 2 : 1))
                throw new TypeError("'" + text + "' is not a valid easing");
            return { text: pos === 'end' || pos === 'jump-end' ? 'steps(' + n + ')' : 'steps(' + n + ', ' + pos + ')', fn: stepsEasing(n, pos) };
        }
        if ((m = /^linear\((.*)\)$/.exec(s))) return { text: s, fn: linearEasing(m[1]) };
        throw new TypeError("'" + text + "' is not a valid easing");
    }
    var LINEAR = parseEasing('linear');

    /* ---- interpolating values, from their text ---- */
    var NUM = /calc\(\s*([-+]?[\d.eE+-]*\d)(%|px)\s*([-+])\s*([\d.eE+-]*\d)(%|px)\s*\)|[-+]?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?(%|[a-zA-Z]+)?/g;
    function tokens(text) {
        var lits = [], nums = [], at = 0, m;
        NUM.lastIndex = 0;
        while ((m = NUM.exec(text))) {
            if (m[1] !== undefined) {
                var c1 = parseFloat(m[1]), c2 = (m[3] === '-' ? -1 : 1) * parseFloat(m[4]);
                lits.push(text.slice(at, m.index));
                nums.push({ v: 0, u: 'lp', pct: (m[2] === '%' ? c1 : 0) + (m[5] === '%' ? c2 : 0), px: (m[2] === 'px' ? c1 : 0) + (m[5] === 'px' ? c2 : 0) });
                at = m.index + m[0].length;
                continue;
            }
            /* (inside a name: translate3d, h1, a color's #123) */
            var c = m.index ? text[m.index - 1] : '';
            if (/[a-zA-Z_#-]/.test(c) || (/[-+]/.test(m[0][0]) && /[\w)]/.test(c))) continue;
            lits.push(text.slice(at, m.index));
            nums.push({ v: parseFloat(m[0]), u: (m[6] || '').toLowerCase() });
            at = m.index + m[0].length;
        }
        lits.push(text.slice(at));
        return { lits: lits, nums: nums };
    }
    function fmt(v) { return String(Math.round(v * 1e5) / 1e5); }
    var NONNEG = /^(background-size|mask-size|border-image-(slice|width|outset)|mask-border-(slice|width|outset)|font-stretch|font-width|tab-size|hyphenate-limit-|width|height|min-|max-|padding|border(-[a-z]+)*-(width|radius)|font-size|line-height|flex-grow|flex-shrink|flex-basis|outline-width|column-width|column-height|column-rule-width|row-rule-width|column-gap|row-gap|gap$|perspective$|border-spacing|shape-margin|fit-tolerance|letter-spacing-none|interest-delay)/;
    var INTEGER = /^(z-index|order|orphans|widows|column-count|flood-none)$/;
    function finish(prop, v) {
        /* (a gap rule's width snaps as a border's does) */
        if (/^(column|row)-rule-width$/.test(prop)) return v <= 0 ? 0 : v < 1 ? 1 : Math.floor(v + 0.02);
        /* (no size at all is the size it was) */
        if (prop === 'zoom') return v <= 0 ? 1 : v;
        if (prop === 'opacity' || /-opacity$/.test(prop) || prop === 'shape-image-threshold') v = Math.max(0, Math.min(1, v));
        else if (INTEGER.test(prop)) {
            v = Math.round(v + 1e-3);   /* (a half reached through an easing's rounding: up) */
            /* (never under one of these) */
            if (v < 1 && (prop === 'widows' || prop === 'orphans' || prop === 'column-count')) v = 1;
        }
        else if (NONNEG.test(prop) && v < 0) v = 0;
        return v;
    }
    /* (in a color function the channels are whole numbers and alpha at most 1) */
    function tidyColors(s) {
        return s.replace(/rgba?\(([^()]*)\)/g, function (all, body) {
            var v = body.split(',').map(parseFloat);
            if (v.length < 3 || v.some(isNaN)) return all;
            var rgb = v.slice(0, 3).map(function (c) { return Math.max(0, Math.min(255, Math.round(c + 0.002))); });
            if (v.length === 4 && v[3] < 1) return 'rgba(' + rgb.join(', ') + ', ' + fmt(Math.max(0, v[3])) + ')';
            return 'rgb(' + rgb.join(', ') + ')';
        });
    }
    function combine(prop, a, b, how) {
        /* (a radius by keyword has nothing to interpolate) */
        if (SHAPE_PROP.test(prop) && /(circle|ellipse)\([^()]*(closest|farthest)-/.test(String(a) + String(b))) return null;
        /* (a polygon without rounding has it at nothing) */
        if (SHAPE_PROP.test(prop) && /^\s*polygon\(/i.test(String(a)) && /^\s*polygon\(/i.test(String(b))) {
            var hasR = /polygon\(\s*((?:nonzero|evenodd)\s*,?\s*)?round\b/i;
            var addR = function (s) { return s.replace(/polygon\(\s*((?:nonzero|evenodd)\s*,\s*)?/i, 'polygon($1round 0px, '); };
            if (hasR.test(a) !== hasR.test(b)) { if (hasR.test(a)) b = addR(b); else a = addR(a); }
        }
        var ta = tokens(a), tb = tokens(b);
        if (ta.nums.length !== tb.nums.length || !ta.nums.length) return null;
        for (var i = 0; i < ta.lits.length; i++) if (ta.lits[i].toLowerCase() !== tb.lits[i].toLowerCase()) return null;
        var out = ta.lits[0];
        for (var k = 0; k < ta.nums.length; k++) {
            var x = ta.nums[k], y = tb.nums[k], ux = x.u || (x.v === 0 ? y.u : ''), uy = y.u || (y.v === 0 ? x.u : '');
            /* (lengths and percentages: each part by itself, the percentage first) */
            if ((ux === 'lp' || uy === 'lp' || (ux === '%' && uy === 'px') || (ux === 'px' && uy === '%')) &&
                /^(lp|%|px)$/.test(ux) && /^(lp|%|px)$/.test(uy)) {
                var px0 = x.u === 'lp' ? x.px : ux === 'px' ? x.v : 0, pc0 = x.u === 'lp' ? x.pct : ux === '%' ? x.v : 0;
                var px1 = y.u === 'lp' ? y.px : uy === 'px' ? y.v : 0, pc1 = y.u === 'lp' ? y.pct : uy === '%' ? y.v : 0;
                var pxv = how(px0, px1), pcv = how(pc0, pc1);
                if (!pcv && !pxv) out += '0%';
                else if (!pcv) out += fmt(finish(prop, pxv)) + 'px';
                else if (!pxv) out += fmt(finish(prop, pcv)) + '%';
                else out += 'calc(' + fmt(pcv) + '%' + (pxv < 0 ? ' - ' : ' + ') + fmt(Math.abs(pxv)) + 'px)';
            } else if (/^m?s$/.test(ux) && /^m?s$/.test(uy)) {
                /* (times: in seconds, whatever each was given in) */
                out += fmt(finish(prop, how(ux === 'ms' ? x.v / 1000 : x.v, uy === 'ms' ? y.v / 1000 : y.v))) + 's';
            } else if (ux === uy) {
                out += fmt(finish(prop, how(x.v, y.v))) + ux;
            } else if (/^(%|px|em|rem|vw|vh|ch|ex)$/.test(ux) && /^(%|px|em|rem|vw|vh|ch|ex)$/.test(uy)) {
                /* (px and %: a calc(), the percentage first) */
                var p = how(x.v, 0), q = how(0, y.v);
                var first = uy === '%' ? fmt(q) + uy : fmt(p) + ux, second = uy === '%' ? p : q, unit = uy === '%' ? ux : uy;
                /* (a part that comes to nothing goes, as a calc()'s does in computing it) */
                if (!second) out += first;
                else if (!(uy === '%' ? q : p)) out += fmt(second) + unit;
                else out += 'calc(' + first + (second < 0 ? ' - ' : ' + ') + fmt(Math.abs(second)) + unit + ')';
            } else {
                return null;
            }
            out += ta.lits[k + 1];
        }
        out = out.replace(/\b(circle|ellipse)\(-[\d.]+(px|%)/g, function (all, fn, u) { return fn + '(0' + u; })
                 .replace(/\bellipse\(([^ ]+) -[\d.]+(px|%)/g, function (all, r, u) { return 'ellipse(' + r + ' 0' + u; })
                 .replace(/\bround -[\d.]+(px|%)/g, function (all, u) { return 'round 0' + u; });
        return tidyColors(out);
    }
    /* (a transform's none: the functions of the other, doing nothing) */
    function neutralFunctions(list) {
        return list.replace(/([a-zA-Z0-9]+)\(([^()]*)\)/g, function (all, name, args) {
            var n = name.toLowerCase(), parts = args.split(',');
            var neutral = n.indexOf('scale') === 0 ? '1' : '0';
            if (n === 'matrix') return 'matrix(1, 0, 0, 1, 0, 0)';
            if (n === 'matrix3d') return 'matrix3d(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1)';
            return name + '(' + parts.map(function (p) {
                var m = /[a-zA-Z%]+\s*$/.exec(p.trim());
                return neutral + (m && neutral === '0' ? m[0] : '');
            }).join(', ') + ')';
        });
    }
    /* ---- transform lists: composing and interpolating (CSS Transforms 1, 2).
     * Every function as its primitive; what doesn't pair up, as matrices.
     * Matrices are column-major, as matrix3d's arguments are. ---- */
    var tfEl = null;
    var nowShift = 0;   /* (__cyberWebAnimSampleAt: the document timeline read that far ahead) */
    /* (inside the frame's update: what is sampled there may go by the last
     * layout's boxes, the frame lays out after it) */
    var inTick = 0;
    function tfBox(ta, tb) {
        var w = 0, h = 0;
        if (tfEl && (ta === undefined || String(ta).indexOf('%') >= 0 || String(tb).indexOf('%') >= 0)) {
            var laid = inTick && global.__cyberLaidBox ? global.__cyberLaidBox(tfEl, true) : null;
            if (laid) return { w: laid[0], h: laid[1] };
            try { w = tfEl.offsetWidth || 0; h = tfEl.offsetHeight || 0; } catch (e) { /* (not laid out) */ }
        }
        return { w: w, h: h };
    }
    var DEG = Math.PI / 180;
    function tfAng(t) {
        var v = parseFloat(t), m = /[a-zA-Z]+\s*$/.exec(t), u = m ? m[0].trim().toLowerCase() : 'deg';
        return u === 'rad' ? v / DEG : u === 'grad' ? v * 0.9 : u === 'turn' ? v * 360 : v;
    }
    function tfLen(t) {
        var out = { px: 0, pct: 0 }, re = /([-+]?\s*(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?)(%|[a-zA-Z]*)/g, m, s = String(t);
        while ((m = re.exec(s))) {
            var v = parseFloat(m[1].replace(/\s+/g, ''));
            if (m[2] === '%') { out.pct += v; out.has = true; } else out.px += v;
        }
        return out;
    }
    function tfNum(t) { var v = parseFloat(t); return /%\s*$/.test(t) ? v / 100 : v; }
    function tfArgs(text) {
        var out = [], depth = 0, cur = '';
        for (var i = 0; i < text.length; i++) {
            var c = text[i];
            if (c === '(') depth++;
            if (c === ')') depth--;
            if (!depth && (c === ',' || c === ' ')) { if (cur) out.push(cur); cur = ''; } else cur += c;
        }
        if (cur) out.push(cur);
        return out;
    }
    function tfAxis(x, y, z, deg) {
        var l = Math.sqrt(x * x + y * y + z * z);
        if (!l) return { k: 'rotate', a: [0, 0, 1, 0] };
        return { k: 'rotate', a: [x / l, y / l, z / l, deg] };
    }
    function tfParse(text) {
        var out = [], re = /([a-zA-Z][a-zA-Z0-9]*)\s*\(((?:[^()]|\([^()]*\))*)\)/g, m, Z = { px: 0, pct: 0 };
        while ((m = re.exec(text))) {
            var n = m[1].toLowerCase(), a = tfArgs(m[2]);
            switch (n) {
            case 'translate': out.push({ k: 'translate', a: [tfLen(a[0]), a.length > 1 ? tfLen(a[1]) : Z, Z] }); break;
            case 'translatex': out.push({ k: 'translate', a: [tfLen(a[0]), Z, Z] }); break;
            case 'translatey': out.push({ k: 'translate', a: [Z, tfLen(a[0]), Z] }); break;
            case 'translatez': out.push({ k: 'translate', a: [Z, Z, tfLen(a[0])] }); break;
            case 'translate3d': out.push({ k: 'translate', a: [tfLen(a[0]), tfLen(a[1]), tfLen(a[2])] }); break;
            case 'scale': out.push({ k: 'scale', a: [tfNum(a[0]), a.length > 1 ? tfNum(a[1]) : tfNum(a[0]), 1] }); break;
            case 'scalex': out.push({ k: 'scale', a: [tfNum(a[0]), 1, 1] }); break;
            case 'scaley': out.push({ k: 'scale', a: [1, tfNum(a[0]), 1] }); break;
            case 'scalez': out.push({ k: 'scale', a: [1, 1, tfNum(a[0])] }); break;
            case 'scale3d': out.push({ k: 'scale', a: [tfNum(a[0]), tfNum(a[1]), tfNum(a[2])] }); break;
            case 'rotate': case 'rotatez': out.push(tfAxis(0, 0, 1, tfAng(a[0]))); break;
            case 'rotatex': out.push(tfAxis(1, 0, 0, tfAng(a[0]))); break;
            case 'rotatey': out.push(tfAxis(0, 1, 0, tfAng(a[0]))); break;
            case 'rotate3d': out.push(tfAxis(parseFloat(a[0]), parseFloat(a[1]), parseFloat(a[2]), tfAng(a[3]))); break;
            case 'skew': out.push({ k: 'skew', a: [tfAng(a[0]), a.length > 1 ? tfAng(a[1]) : 0] }); break;
            case 'skewx': out.push({ k: 'skew', a: [tfAng(a[0]), 0], o: 'x' }); break;
            case 'skewy': out.push({ k: 'skew', a: [0, tfAng(a[0])], o: 'y' }); break;
            case 'perspective': out.push({ k: 'perspective', a: [a[0] === 'none' ? Infinity : parseFloat(a[0])] }); break;
            case 'matrix': out.push({ k: 'matrix', m: [+a[0], +a[1], 0, 0, +a[2], +a[3], 0, 0, 0, 0, 1, 0, +a[4], +a[5], 0, 1] }); break;
            case 'matrix3d': out.push({ k: 'matrix', m: a.map(Number) }); break;
            default: return null;
            }
        }
        return out;
    }
    function tfIdentity(f) {
        var Z = { px: 0, pct: 0 };
        switch (f.k) {
        case 'translate': return { k: 'translate', a: [Z, Z, Z] };
        case 'scale': return { k: 'scale', a: [1, 1, 1] };
        case 'rotate': return { k: 'rotate', a: [f.a[0], f.a[1], f.a[2], 0] };
        case 'skew': return { k: 'skew', a: [0, 0] };
        case 'perspective': return { k: 'perspective', a: [Infinity] };
        default: return { k: 'matrix', m: M4_ID.slice() };
        }
    }
    var M4_ID = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1];
    function m4Mul(a, b) {
        var r = new Array(16);
        for (var c = 0; c < 4; c++) for (var w = 0; w < 4; w++) {
            var v = 0;
            for (var k = 0; k < 4; k++) v += a[k * 4 + w] * b[c * 4 + k];
            r[c * 4 + w] = v;
        }
        return r;
    }
    function tfMatrix(f, box) {
        var m = M4_ID.slice(), a = f.a, r;
        switch (f.k) {
        case 'translate':
            m[12] = a[0].px + a[0].pct * box.w / 100;
            m[13] = a[1].px + a[1].pct * box.h / 100;
            m[14] = a[2].px;
            return m;
        case 'scale': m[0] = a[0]; m[5] = a[1]; m[10] = a[2]; return m;
        case 'rotate':
            r = a[3] * DEG;
            var c = Math.cos(r), s = Math.sin(r), t = 1 - c, x = a[0], y = a[1], z = a[2];
            m[0] = t * x * x + c; m[1] = t * x * y + s * z; m[2] = t * x * z - s * y;
            m[4] = t * x * y - s * z; m[5] = t * y * y + c; m[6] = t * y * z + s * x;
            m[8] = t * x * z + s * y; m[9] = t * y * z - s * x; m[10] = t * z * z + c;
            return m;
        case 'skew': m[4] = Math.tan(a[0] * DEG); m[1] = Math.tan(a[1] * DEG); return m;
        case 'perspective': if (isFinite(a[0])) m[11] = -1 / Math.max(a[0], 1); return m;
        default: return f.m;
        }
    }
    function tfListMatrix(list, box) {
        var m = M4_ID.slice();
        for (var i = 0; i < list.length; i++) m = m4Mul(m, tfMatrix(list[i], box));
        return m;
    }
    function fine(v) { return String(Math.round(v * 1e8) / 1e8); }
    function tfText(f, box) {
        var a = f.a;
        switch (f.k) {
        case 'translate':
            return 'translate3d(' + fine(a[0].px + a[0].pct * box.w / 100) + 'px, ' + fine(a[1].px + a[1].pct * box.h / 100) + 'px, ' + fine(a[2].px) + 'px)';
        case 'scale': return 'scale3d(' + fine(a[0]) + ', ' + fine(a[1]) + ', ' + fine(a[2]) + ')';
        case 'rotate': return 'rotate3d(' + fine(a[0]) + ', ' + fine(a[1]) + ', ' + fine(a[2]) + ', ' + fine(a[3]) + 'deg)';
        case 'skew': return 'skew(' + fine(a[0]) + 'deg, ' + fine(a[1]) + 'deg)';
        case 'perspective': return isFinite(a[0]) ? 'perspective(' + fine(a[0]) + 'px)' : 'perspective(none)';
        default: return 'matrix3d(' + f.m.map(fine).join(', ') + ')';
        }
    }
    function is2D(m) {
        return m[2] === 0 && m[3] === 0 && m[6] === 0 && m[7] === 0 && m[8] === 0 && m[9] === 0 && m[10] === 1 && m[11] === 0 && m[14] === 0 && m[15] === 1;
    }
    /* (CSS Transforms 1: decomposing a 2D matrix) */
    function dec2(m) {
        var r0x = m[0], r0y = m[1], r1x = m[4], r1y = m[5];
        var s0 = Math.sqrt(r0x * r0x + r0y * r0y), s1 = Math.sqrt(r1x * r1x + r1y * r1y);
        if (r0x * r1y - r0y * r1x < 0) { if (r0x < r1y) s0 = -s0; else s1 = -s1; }
        if (s0) { r0x /= s0; r0y /= s0; }
        if (s1) { r1x /= s1; r1y /= s1; }
        var angle = Math.atan2(r0y, r0x), sn = -r0y, cs = r0x, a = r0x, b = r0y, c = r1x, d = r1y;
        if (angle) {
            r0x = cs * a + sn * c; r0y = cs * b + sn * d;
            r1x = -sn * a + cs * c; r1y = -sn * b + cs * d;
        }
        return { t: [m[12], m[13]], s: [s0, s1], ang: angle / DEG, r: [r0x, r0y, r1x, r1y] };
    }
    function rec2(tx, ty, s0, s1, ang, r) {
        var rd = ang * DEG, c = Math.cos(rd), s = Math.sin(rd);
        /* rotation * remainder * scale */
        var a = c * r[0] - s * r[1], b = s * r[0] + c * r[1], d = c * r[2] - s * r[3], e = s * r[2] + c * r[3];
        return [a * s0, b * s0, 0, 0, d * s1, e * s1, 0, 0, 0, 0, 1, 0, tx, ty, 0, 1];
    }
    function lerp2(A, B, t) {
        var a = dec2(A), b = dec2(B);
        if ((a.s[0] < 0 && b.s[1] < 0) || (a.s[1] < 0 && b.s[0] < 0)) {
            a.s[0] = -a.s[0]; a.s[1] = -a.s[1];
            a.ang += a.ang < 0 ? 180 : -180;
        }
        if (!a.ang) a.ang = 360;
        if (!b.ang) b.ang = 360;
        if (Math.abs(a.ang - b.ang) > 180) { if (a.ang > b.ang) a.ang -= 360; else b.ang -= 360; }
        var l = function (x, y) { return x + (y - x) * t; };
        return rec2(l(a.t[0], b.t[0]), l(a.t[1], b.t[1]), l(a.s[0], b.s[0]), l(a.s[1], b.s[1]), l(a.ang, b.ang),
                    [l(a.r[0], b.r[0]), l(a.r[1], b.r[1]), l(a.r[2], b.r[2]), l(a.r[3], b.r[3])]);
    }
    function det3(a, b, c, d, e, f, g, h, i) { return a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g); }
    function m4Det(m) {
        var d = 0;
        for (var c = 0; c < 4; c++) {
            var rows = [];
            for (var k = 0; k < 4; k++) if (k !== c) rows.push(k);
            d += (c % 2 ? -1 : 1) * m[c * 4] * det3(m[rows[0] * 4 + 1], m[rows[0] * 4 + 2], m[rows[0] * 4 + 3],
                                                    m[rows[1] * 4 + 1], m[rows[1] * 4 + 2], m[rows[1] * 4 + 3],
                                                    m[rows[2] * 4 + 1], m[rows[2] * 4 + 2], m[rows[2] * 4 + 3]);
        }
        return d;
    }
    function m4Inverse(m) {
        var d = m4Det(m), out = new Array(16);
        for (var c = 0; c < 4; c++) for (var r = 0; r < 4; r++) {
            var cols = [0, 1, 2, 3].filter(function (x) { return x !== c; }), rws = [0, 1, 2, 3].filter(function (x) { return x !== r; });
            var v = det3(m[cols[0] * 4 + rws[0]], m[cols[0] * 4 + rws[1]], m[cols[0] * 4 + rws[2]],
                         m[cols[1] * 4 + rws[0]], m[cols[1] * 4 + rws[1]], m[cols[1] * 4 + rws[2]],
                         m[cols[2] * 4 + rws[0]], m[cols[2] * 4 + rws[1]], m[cols[2] * 4 + rws[2]]);
            out[r * 4 + c] = ((c + r) % 2 ? -v : v) / d;
        }
        return out;
    }
    /* (CSS Transforms 2: decomposing a 3D matrix) */
    function dec3(src) {
        if (!src[15]) return null;
        var m = src.map(function (v) { return v / src[15]; }), pm = m.slice();
        pm[3] = pm[7] = pm[11] = 0; pm[15] = 1;
        if (Math.abs(m4Det(pm)) < 1e-12) return null;
        var persp = [0, 0, 0, 1];
        if (m[3] || m[7] || m[11]) {
            var inv = m4Inverse(pm), rhs = [m[3], m[7], m[11], m[15]];
            /* (the inverse's transpose, on the right hand side) */
            for (var i = 0; i < 4; i++) persp[i] = rhs[0] * inv[i * 4] + rhs[1] * inv[i * 4 + 1] + rhs[2] * inv[i * 4 + 2] + rhs[3] * inv[i * 4 + 3];
        }
        var row = [[m[0], m[1], m[2]], [m[4], m[5], m[6]], [m[8], m[9], m[10]]];
        var len = function (v) { return Math.sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); };
        var dot = function (a, b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
        var comb = function (a, b, x, y) { return [a[0] * x + b[0] * y, a[1] * x + b[1] * y, a[2] * x + b[2] * y]; };
        var scale = [0, 0, 0], skew = [0, 0, 0];
        scale[0] = len(row[0]);
        if (scale[0]) row[0] = comb(row[0], row[0], 1 / scale[0], 0);
        skew[0] = dot(row[0], row[1]);
        row[1] = comb(row[1], row[0], 1, -skew[0]);
        scale[1] = len(row[1]);
        if (scale[1]) { row[1] = comb(row[1], row[1], 1 / scale[1], 0); skew[0] /= scale[1]; }
        skew[1] = dot(row[0], row[2]);
        row[2] = comb(row[2], row[0], 1, -skew[1]);
        skew[2] = dot(row[1], row[2]);
        row[2] = comb(row[2], row[1], 1, -skew[2]);
        scale[2] = len(row[2]);
        if (scale[2]) { row[2] = comb(row[2], row[2], 1 / scale[2], 0); skew[1] /= scale[2]; skew[2] /= scale[2]; }
        var cross = [row[1][1] * row[2][2] - row[1][2] * row[2][1], row[1][2] * row[2][0] - row[1][0] * row[2][2], row[1][0] * row[2][1] - row[1][1] * row[2][0]];
        if (dot(row[0], cross) < 0) {
            for (var k = 0; k < 3; k++) { scale[k] = -scale[k]; row[k] = comb(row[k], row[k], -1, 0); }
        }
        var q = [0.5 * Math.sqrt(Math.max(1 + row[0][0] - row[1][1] - row[2][2], 0)),
                 0.5 * Math.sqrt(Math.max(1 - row[0][0] + row[1][1] - row[2][2], 0)),
                 0.5 * Math.sqrt(Math.max(1 - row[0][0] - row[1][1] + row[2][2], 0)),
                 0.5 * Math.sqrt(Math.max(1 + row[0][0] + row[1][1] + row[2][2], 0))];
        if (row[2][1] > row[1][2]) q[0] = -q[0];
        if (row[0][2] > row[2][0]) q[1] = -q[1];
        if (row[1][0] > row[0][1]) q[2] = -q[2];
        return { t: [m[12], m[13], m[14]], s: scale, k: skew, q: q, p: persp };
    }
    function rec3(d) {
        var m = M4_ID.slice(), i;
        for (i = 0; i < 4; i++) m[i * 4 + 3] = d.p[i];
        for (i = 0; i < 3; i++) for (var j = 0; j < 4; j++) m[12 + j] += d.t[i] * m[i * 4 + j];
        var q = d.q, x = q[0], y = q[1], z = q[2], w = q[3];
        var rot = M4_ID.slice();
        rot[0] = 1 - 2 * (y * y + z * z); rot[1] = 2 * (x * y + z * w); rot[2] = 2 * (x * z - y * w);
        rot[4] = 2 * (x * y - z * w); rot[5] = 1 - 2 * (x * x + z * z); rot[6] = 2 * (y * z + x * w);
        rot[8] = 2 * (x * z + y * w); rot[9] = 2 * (y * z - x * w); rot[10] = 1 - 2 * (x * x + y * y);
        m = m4Mul(m, rot);
        var skew = M4_ID.slice();
        if (d.k[2]) { skew = M4_ID.slice(); skew[9] = d.k[2]; m = m4Mul(m, skew); }
        if (d.k[1]) { skew = M4_ID.slice(); skew[8] = d.k[1]; m = m4Mul(m, skew); }
        if (d.k[0]) { skew = M4_ID.slice(); skew[4] = d.k[0]; m = m4Mul(m, skew); }
        for (i = 0; i < 3; i++) for (var c = 0; c < 4; c++) m[i * 4 + c] *= d.s[i];
        return m;
    }
    function slerp(a, b, t) {
        var dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3], sign = 1;
        if (dot < 0) { dot = -dot; sign = -1; }
        if (dot >= 1 - 1e-12) return a.slice();
        var th = Math.acos(dot), w = Math.sin(t * th) / Math.sqrt(1 - dot * dot);
        var ka = Math.cos(t * th) - dot * w, kb = sign * w;
        return [0, 1, 2, 3].map(function (i) { return a[i] * ka + b[i] * kb; });
    }
    /* (null when either won't decompose: the caller steps the whole list) */
    function tfLerpMatrixOrNull(A, B, t) {
        var a = dec3(A), b = dec3(B);
        if (!a || !b) return null;
        return tfLerpMatrix(A, B, t);
    }
    function tfLerpMatrix(A, B, t) {
        var a = dec3(A), b = dec3(B);
        if (!a || !b) return t < 0.5 ? A : B;
        var l = function (x, y) { return x.map(function (v, i) { return v + (y[i] - v) * t; }); };
        return rec3({ t: l(a.t, b.t), s: l(a.s, b.s), k: l(a.k, b.k), p: l(a.p, b.p), q: slerp(a.q, b.q, t) });
    }
    function tfAccumMatrix(A, B) {
        var a = dec3(A), b = dec3(B);
        if (!a || !b) return B;
        var sum = function (x, y) { return x.map(function (v, i) { return v + y[i]; }); };
        var x = a.q, y = b.q;
        var q = [x[3] * y[0] + x[0] * y[3] + x[1] * y[2] - x[2] * y[1],
                 x[3] * y[1] - x[0] * y[2] + x[1] * y[3] + x[2] * y[0],
                 x[3] * y[2] + x[0] * y[1] - x[1] * y[0] + x[2] * y[3],
                 x[3] * y[3] - x[0] * y[0] - x[1] * y[1] - x[2] * y[2]];
        return rec3({ t: sum(a.t, b.t), k: sum(a.k, b.k), q: q,
                      s: a.s.map(function (v, i) { return v + b.s[i] - 1; }),
                      p: [a.p[0] + b.p[0], a.p[1] + b.p[1], a.p[2] + b.p[2], a.p[3] + b.p[3] - 1] });
    }
    /* A pair of one primitive, combined by how; null when they don't pair. */
    function tfSameAxis(a, b) { return !a.a[3] || !b.a[3] || (a.a[0] === b.a[0] && a.a[1] === b.a[1] && a.a[2] === b.a[2]); }
    function tfPair(a, b, how, box, matrixHow) {
        if (a.k !== b.k) return null;
        if (a.k === 'skew' && a.o && b.o && a.o !== b.o) return null;   /* (skewX and skewY: not one another) */
        switch (a.k) {
        case 'translate':
            return { k: a.k, a: a.a.map(function (v, i) { return { px: how(v.px, b.a[i].px), pct: how(v.pct, b.a[i].pct) }; }) };
        case 'skew':
            return { k: a.k, a: [how(a.a[0], b.a[0]), how(a.a[1], b.a[1])] };
        case 'rotate':
            if (tfSameAxis(a, b)) {
                var ax = a.a[3] ? a : b;
                return { k: a.k, a: [ax.a[0], ax.a[1], ax.a[2], how(a.a[3], b.a[3])] };
            }
            return { k: 'matrix', m: matrixHow(tfMatrix(a, box), tfMatrix(b, box)) };
        default: return undefined;
        }
    }
    /* (the same step as functions, for what typed OM reads: percentages kept,
     * each function by its family; what mixes units or axes: null) */
    var tfLast = new WeakMap();
    function tfOne(s) {
        var m = /^([a-zA-Z0-9]+)\(([^()]*)\)$/.exec(s.trim());
        if (!m) return null;
        var n = m[1].toLowerCase(), v = m[2].trim().split(/\s*,\s*|\s+/);
        return { n: n, v: v };
    }
    function tfSplit(s) {
        return s === 'none' ? [] : (String(s).match(/[a-zA-Z0-9]+\([^()]*\)/g) || []);
    }
    function tfRound(x) { return '' + (+(+x).toFixed(6)); }
    function tfDim(a, b, t) {
        var ma = /^([-+]?[\d.]+(?:e[-+]?\d+)?)([a-z%]*)$/i.exec(a), mb = /^([-+]?[\d.]+(?:e[-+]?\d+)?)([a-z%]*)$/i.exec(b);
        if (!ma || !mb) return null;
        var x = +ma[1], y = +mb[1], u = ma[2].toLowerCase(), w = mb[2].toLowerCase();
        if (!x && !y) return '0px';
        if (!x) u = w;
        else if (!y) w = u;
        if (u !== w) return null;
        var z = x + (y - x) * t;
        return tfRound(z) + (u || 'px');
    }
    function tfDeg(a) {
        var m = /^([-+]?[\d.]+(?:e[-+]?\d+)?)(deg|rad|grad|turn)?$/i.exec(a);
        if (!m) return null;
        var k = (m[2] || 'deg').toLowerCase();
        return +m[1] * (k === 'rad' ? 180 / Math.PI : k === 'grad' ? 0.9 : k === 'turn' ? 360 : 1);
    }
    function tfTranslate(f) {
        var v = f.v;
        switch (f.n) {
        case 'translatex': return [v[0], '0', '0', false];
        case 'translatey': return ['0', v[0], '0', false];
        case 'translatez': return ['0', '0', v[0], true];
        case 'translate': return [v[0], v[1] || '0', '0', false];
        case 'translate3d': return [v[0], v[1], v[2], true];
        }
        return null;
    }
    function tfScale(f) {
        var v = f.v;
        switch (f.n) {
        case 'scalex': return [+v[0], 1, 1, false];
        case 'scaley': return [1, +v[0], 1, false];
        case 'scalez': return [1, 1, +v[0], true];
        case 'scale': return [+v[0], v.length > 1 ? +v[1] : +v[0], 1, false];
        case 'scale3d': return [+v[0], +v[1], +v[2], true];
        }
        return null;
    }
    function tfRotate(f) {
        var v = f.v;
        switch (f.n) {
        case 'rotate': return [0, 0, 1, tfDeg(v[0]), false];
        case 'rotatez': return [0, 0, 1, tfDeg(v[0]), true];
        case 'rotatex': return [1, 0, 0, tfDeg(v[0]), true];
        case 'rotatey': return [0, 1, 0, tfDeg(v[0]), true];
        case 'rotate3d': return [+v[0], +v[1], +v[2], tfDeg(v[3]), true];
        }
        return null;
    }
    function tfTypedOne(a, b, t) {
        var pa = tfTranslate(a), pb = tfTranslate(b);
        if (pa && pb) {
            var r = [tfDim(pa[0], pb[0], t), tfDim(pa[1], pb[1], t), tfDim(pa[2], pb[2], t)];
            if (r[0] === null || r[1] === null || r[2] === null) return null;
            return pa[3] || pb[3] ? 'translate3d(' + r.join(', ') + ')' : 'translate(' + r[0] + ', ' + r[1] + ')';
        }
        pa = tfScale(a); pb = tfScale(b);
        if (pa && pb) {
            var sc = [0, 1, 2].map(function (i) { return tfRound(pa[i] + (pb[i] - pa[i]) * t); });
            return pa[3] || pb[3] ? 'scale3d(' + sc.join(', ') + ')' : 'scale(' + sc[0] + ', ' + sc[1] + ')';
        }
        pa = tfRotate(a); pb = tfRotate(b);
        if (pa && pb) {
            var deg = tfRound(pa[3] + (pb[3] - pa[3]) * t) + 'deg';
            if (!pa[4] && !pb[4]) return 'rotate(' + deg + ')';
            var ax = pa[3] === 0 ? pb : pa;
            if (pa[3] !== 0 && pb[3] !== 0 && (pa[0] !== pb[0] || pa[1] !== pb[1] || pa[2] !== pb[2])) return null;
            return 'rotate3d(' + ax[0] + ', ' + ax[1] + ', ' + ax[2] + ', ' + deg + ')';
        }
        if (a.n === b.n && /^skew[xy]?$/.test(a.n)) {
            var sk = [];
            for (var i = 0; i < Math.max(a.v.length, b.v.length); i++) {
                var dx = tfDeg(a.v[i] || '0'), dy = tfDeg(b.v[i] || '0');
                if (dx === null || dy === null) return null;
                sk.push(tfRound(dx + (dy - dx) * t) + 'deg');
            }
            return (a.n === 'skew' ? 'skew' : a.n === 'skewx' ? 'skewX' : 'skewY') + '(' + sk.join(', ') + ')';
        }
        if (a.n === 'perspective' && b.n === 'perspective') {
            var ia = a.v[0] === 'none' ? 0 : 1 / parseFloat(a.v[0]), ib = b.v[0] === 'none' ? 0 : 1 / parseFloat(b.v[0]);
            var iv = ia + (ib - ia) * t;
            return 'perspective(' + (iv > 0 ? tfRound(1 / iv) + 'px' : 'none') + ')';
        }
        return null;
    }
    function tfTyped(el) {
        var l = tfLast.get(el);
        if (!l) return null;
        var A = tfSplit(l[0]), B = tfSplit(l[1]), out = [];
        if (A.length !== B.length || !A.length) return null;
        for (var i = 0; i < A.length; i++) {
            var fa = tfOne(A[i]), fb = tfOne(B[i]);
            var r = fa && fb ? tfTypedOne(fa, fb, l[2]) : null;
            if (r === null) return null;
            out.push(r);
        }
        return out.join(' ');
    }
    Object.defineProperty(global, '__cyberAnimTransform', { value: tfTyped, configurable: true, writable: true, enumerable: false });
    /* (what commitStyles() writes: each function by its own name, or the
     * primitive two names share, its lengths unresolved) */
    var TF_NAME = { translatex: 'translateX', translatey: 'translateY', translatez: 'translateZ', rotatex: 'rotateX', rotatey: 'rotateY',
                    rotatez: 'rotateZ', scalex: 'scaleX', scaley: 'scaleY', scalez: 'scaleZ' };
    function tfCommitOne(a, b, t) {
        var same = a.n === b.n, name = TF_NAME[a.n] || a.n, pa = tfTranslate(a), pb = tfTranslate(b);
        if (pa && pb) {
            var r = [tfDim(pa[0], pb[0], t), tfDim(pa[1], pb[1], t), tfDim(pa[2], pb[2], t)];
            if (r[0] === null || r[1] === null || r[2] === null) return null;
            var zero = function (v) { return parseFloat(v) === 0; };
            if (same && a.n === 'translatex') return 'translateX(' + r[0] + ')';
            if (same && a.n === 'translatey') return 'translateY(' + r[1] + ')';
            if (same && a.n === 'translatez') return 'translateZ(' + r[2] + ')';
            if (pa[3] || pb[3]) return 'translate3d(' + r.join(', ') + ')';
            return 'translate(' + r[0] + (zero(r[1]) ? '' : ', ' + r[1]) + ')';
        }
        pa = tfScale(a); pb = tfScale(b);
        if (pa && pb) {
            var sc = [0, 1, 2].map(function (i) { return tfRound(pa[i] + (pb[i] - pa[i]) * t); });
            if (same && a.n === 'scalex') return 'scaleX(' + sc[0] + ')';
            if (same && a.n === 'scaley') return 'scaleY(' + sc[1] + ')';
            if (same && a.n === 'scalez') return 'scaleZ(' + sc[2] + ')';
            if (pa[3] || pb[3]) return 'scale3d(' + sc.join(', ') + ')';
            return 'scale(' + sc[0] + (sc[1] === sc[0] ? '' : ', ' + sc[1]) + ')';
        }
        pa = tfRotate(a); pb = tfRotate(b);
        if (pa && pb && same && a.n !== 'rotate3d') {
            if (pa[3] === null || pb[3] === null) return null;
            return name + '(' + tfRound(pa[3] + (pb[3] - pa[3]) * t) + 'deg)';
        }
        return tfTypedOne(a, b, t);
    }
    function tfCommit(ta, tb, t) {
        var A = tfSplit(ta), B = tfSplit(tb), out = [];
        if (A.length !== B.length || !A.length) return null;
        for (var i = 0; i < A.length; i++) {
            var fa = tfOne(A[i]), fb = tfOne(B[i]);
            if (!fa || !fb || /^matrix/.test(fa.n) || /^matrix/.test(fb.n)) return null;
            var r = tfCommitOne(fa, fb, t);
            if (r === null) return null;
            out.push(r);
        }
        return out.join(' ');
    }
    var tfCommitting = false;
    function tfInterpolate(ta, tb, t) {
        if (tfCommitting) {
            var cr = tfCommit(ta, tb, t);
            if (cr !== null) return cr;
            tfCommitting = false;
            var mr = tfInterpolate(ta, tb, t);
            tfCommitting = true;
            /* (a 2D matrix as matrix()) */
            var mm = mr && /^matrix3d\(([^()]*)\)$/.exec(mr);
            if (mm) {
                var m = mm[1].split(/\s*,\s*/).map(Number);
                if (m.length === 16 && is2D(m)) return 'matrix(' + [m[0], m[1], m[4], m[5], m[12], m[13]].map(fine).join(', ') + ')';
            }
            return mr;
        }
        if (tfEl) tfLast.set(tfEl, [ta, tb, t]);
        var la = tfParse(ta === 'none' ? '' : ta), lb = tfParse(tb === 'none' ? '' : tb);
        if (!la || !lb) return null;
        /* (the box only for a percentage: offsetWidth lays the page out, each frame of an animated transform) */
        var box = tfBox(ta, tb), out = [], n = Math.max(la.length, lb.length);
        var l = function (x, y) { return x + (y - x) * t; };
        var ml = function (A, B) { return tfLerpMatrix(A, B, t); };
        for (var i = 0; i < n; i++) {
            var a = i < la.length ? la[i] : tfIdentity(lb[i]), b = i < lb.length ? lb[i] : tfIdentity(la[i]);
            var r = tfPair(a, b, l, box, ml);
            if (r === undefined) {
                if (a.k === 'scale') r = { k: a.k, a: [l(a.a[0], b.a[0]), l(a.a[1], b.a[1]), l(a.a[2], b.a[2])] };
                else if (a.k === 'perspective') {
                    var ia = isFinite(a.a[0]) ? 1 / Math.max(a.a[0], 1) : 0, ib = isFinite(b.a[0]) ? 1 / Math.max(b.a[0], 1) : 0, iv = l(ia, ib);
                    r = { k: a.k, a: [iv > 0 ? 1 / iv : Infinity] };
                } else {
                    var mm = tfLerpMatrixOrNull(a.m, b.m, t);
                    r = mm ? { k: 'matrix', m: mm } : null;
                }
            }
            if (!r) {
                /* (the rest, as matrices; ones that won't decompose: a step between the wholes) */
                var ra = la.slice(i), rb = lb.slice(i);
                var MA = tfListMatrix(ra, box), MB = tfListMatrix(rb, box), MM = tfLerpMatrixOrNull(MA, MB, t);
                if (!MM) { MA = tfListMatrix(la, box); MB = tfListMatrix(lb, box); out = []; MM = tfLerpMatrixOrNull(MA, MB, t) || (t < 0.5 ? MA : MB); }
                out.push('matrix3d(' + MM.map(fine).join(', ') + ')');
                return out.join(' ');
            }
            out.push(tfText(r, box));
        }
        return out.join(' ') || 'none';
    }
    function tfAccumulate(ta, tb) {
        var la = tfParse(ta === 'none' ? '' : ta), lb = tfParse(tb === 'none' ? '' : tb);
        if (!la || !lb) return tb;
        if (!la.length) return tb;
        if (!lb.length) return ta;
        var box = tfBox(ta, tb), out = [], paired = la.length === lb.length;
        var sum = function (x, y) { return x + y; };
        for (var i = 0; paired && i < la.length; i++) {
            var a = la[i], b = lb[i];
            var r = tfPair(a, b, sum, box, tfAccumMatrix);
            if (r === undefined) {
                if (a.k === 'scale') r = { k: a.k, a: [a.a[0] + b.a[0] - 1, a.a[1] + b.a[1] - 1, a.a[2] + b.a[2] - 1] };
                else if (a.k === 'perspective') {
                    var inv = (isFinite(a.a[0]) ? 1 / a.a[0] : 0) + (isFinite(b.a[0]) ? 1 / b.a[0] : 0);
                    r = { k: a.k, a: [inv > 0 ? 1 / inv : Infinity] };
                } else r = { k: 'matrix', m: tfAccumMatrix(a.m, b.m) };
            }
            if (!r) paired = false; else out.push(tfText(r, box));
        }
        if (paired) return out.join(' ');
        return 'matrix3d(' + tfAccumMatrix(tfListMatrix(la, box), tfListMatrix(lb, box)).map(fine).join(', ') + ')';
    }
    /* (for DOMMatrix: a transform list without relative lengths, or null) */
    Object.defineProperty(global, '__cyberTransformList', { configurable: true, value: function (text) {
        text = String(text).trim();
        if (text === 'none') return { m: M4_ID.slice(), is2D: true };
        if (!global.CSS.supports('transform', text) || /%|[0-9.](?:[a-z]*em|ex|ch|ic|cap|r?lh|[dsl]?v[whib]|[dsl]?vmin|[dsl]?vmax|c[qQ][a-zA-Z]+)\b/.test(text)) return null;
        var list = tfParse(text);
        if (!list || !list.length) return null;
        var m = tfListMatrix(list, { w: 0, h: 0 }), flat = !/3d|translateZ|rotateX|rotateY|scaleZ|perspective/i.test(text);
        return { m: m, is2D: flat };
    } });
    var CORNER_K = { round: 1, squircle: 2, bevel: 0, scoop: -1 };
    function cornerShape(v) { return v in CORNER_K ? 'superellipse(' + CORNER_K[v] + ')' : v; }
    /* ---- translate, rotate, scale ---- */
    function pad3(list, fill) { return [list[0] || fill[0], list[1] || fill[1], list[2] || fill[2]]; }
    function translateParts(v) { return pad3(v === 'none' ? [] : tfArgs(v), ['0px', '0px', '0px']); }
    function scaleParts(v) {
        var a = v === 'none' ? [] : tfArgs(v).map(tfNum);
        return [a.length ? a[0] : 1, a.length > 1 ? a[1] : a.length ? a[0] : 1, a.length > 2 ? a[2] : 1];
    }
    function rotateParts(v) {
        if (v === 'none') return { x: 0, y: 0, z: 1, deg: 0, text: '' };
        var a = tfArgs(v), angle = 0, axis = [];
        a.forEach(function (t) {
            if (/^(x|y|z)$/i.test(t)) axis = t.toLowerCase() === 'x' ? [1, 0, 0] : t.toLowerCase() === 'y' ? [0, 1, 0] : [0, 0, 1];
            else if (/[a-zA-Z]\s*$/.test(t)) angle = tfAng(t);
            else axis.push(parseFloat(t));
        });
        if (axis.length !== 3) axis = [0, 0, 1];
        var l = Math.sqrt(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]) || 1;
        var text = a.filter(function (t) { return !/[a-zA-Z]\s*$/.test(t) || /^(x|y|z)$/i.test(t); }).join(' ');
        return { x: axis[0] / l, y: axis[1] / l, z: axis[2] / l, deg: angle, text: text };
    }
    /* (an axis by name where it has one) */
    function rotateAxisText(x, y, z) {
        var near = function (v, w) { return Math.abs(v - w) < 1e-9; };
        if (near(x, 1) && near(y, 0) && near(z, 0)) return 'x ';
        if (near(x, 0) && near(y, 1) && near(z, 0)) return 'y ';
        if (near(x, 0) && near(y, 0) && near(z, 1)) return '';
        return fine(x) + ' ' + fine(y) + ' ' + fine(z) + ' ';
    }
    function individualInterpolate(prop, a, b, t) {
        var out, i;
        if (prop === 'translate') {
            var ta = translateParts(a), tb = translateParts(b);
            out = [];
            for (i = 0; i < 3; i++) {
                var c = combine(prop, ta[i], tb[i], function (x, y) { return x + (y - x) * t; });
                if (c === null) return t < 0.5 ? a : b;
                out.push(c);
            }
            var zero = function (s) { return /^-?0(\.0*)?(px)?$/.test(s); };
            if (zero(out[2])) { out.pop(); if (zero(out[1])) out.pop(); }
            return out.join(' ');
        }
        if (prop === 'scale') {
            var sa = scaleParts(a), sb = scaleParts(b);
            out = [0, 1, 2].map(function (k) { return sa[k] + (sb[k] - sa[k]) * t; });
            if (Math.abs(out[2] - 1) < 1e-9) { out.pop(); if (Math.abs(out[0] - out[1]) < 1e-9) out.pop(); }
            return out.map(fmt).join(' ');
        }
        var ra = rotateParts(a), rb = rotateParts(b);
        var same = !ra.deg || !rb.deg || (Math.abs(ra.x - rb.x) < 1e-6 && Math.abs(ra.y - rb.y) < 1e-6 && Math.abs(ra.z - rb.z) < 1e-6);
        if (same) {
            var ax = ra.deg || a === 'none' && !rb.deg ? ra : rb, deg = ra.deg + (rb.deg - ra.deg) * t;
            if (!ra.deg && a !== 'none') ax = rb;
            /* (the z axis goes without saying; others as unit vectors) */
            return (ax.text ? rotateAxisText(ax.x, ax.y, ax.z) : '') + fmt(deg) + 'deg';
        }
        var quat = function (r) {
            var h = r.deg * DEG / 2, s = Math.sin(h);
            return [r.x * s, r.y * s, r.z * s, Math.cos(h)];
        };
        /* (the shorter way round: a quaternion and its negation are one rotation) */
        var qa = quat(ra), qb = quat(rb);
        if (qa[0] * qb[0] + qa[1] * qb[1] + qa[2] * qb[2] + qa[3] * qb[3] < 0) qa = qa.map(function (v) { return -v; });
        var q = slerp(qa, qb, t), w = Math.max(-1, Math.min(1, q[3])), an = 2 * Math.acos(w), sn = Math.sin(an / 2);
        if (Math.abs(sn) < 1e-9) return '0deg';
        return rotateAxisText(q[0] / sn, q[1] / sn, q[2] / sn) + fmt(an / DEG) + 'deg';
    }
    /* ---- lists ---- */
    function splitTop(text) {
        var out = [], d = 0, cur = '';
        for (var i = 0; i < text.length; i++) {
            var c = text[i];
            if (c === '(') d++;
            if (c === ')') d--;
            if (c === ',' && !d) { out.push(cur.trim()); cur = ''; } else cur += c;
        }
        out.push(cur.trim());
        return out;
    }
    function gcd(a, b) { return b ? gcd(b, a % b) : a; }
    var REPEATABLE = /^(background|mask)-(position(-[xy])?|size)$/;
    function repeatableInterpolate(prop, a, b, how) {
        var la = splitTop(a), lb = splitTop(b), n = la.length * lb.length / gcd(la.length, lb.length), out = [];
        for (var i = 0; i < n; i++) {
            var ia = la[i % la.length], ib = lb[i % lb.length];
            /* (the same keyword at both ends: as it is, the rest going between) */
            if (ia === ib && /^\s*(contain|cover|auto)\s*$/.test(ia)) { out.push(ia.trim()); continue; }
            /* (positions with edges named: as lengths from the top left, both ends alike) */
            if (/-position$/.test(prop) && /\b(left|right|top|bottom|center)\b/i.test(ia + ib)) { ia = posNormal(ia, prop); ib = posNormal(ib, prop); }
            var v = combine(prop, ia, ib, how);
            if (v === null) return null;
            out.push(v);
        }
        return out.join(', ');
    }
    var CLEAR_SHADOW = 'rgba(0, 0, 0, 0) 0px 0px 0px 0px';
    function shadowInterpolate(prop, a, b, how) {
        var la = a === 'none' ? [] : splitTop(a), lb = b === 'none' ? [] : splitTop(b), n = Math.max(la.length, lb.length), out = [];
        for (var i = 0; i < n; i++) {
            var x = la[i], y = lb[i];
            var inset = /\binset\b/;
            if (x === undefined) x = CLEAR_SHADOW + (inset.test(y) ? ' inset' : '');
            if (y === undefined) y = CLEAR_SHADOW + (inset.test(x) ? ' inset' : '');
            /* (text-shadow has no spread) */
            /* (rgb() against rgba(): the same count of numbers) */
            var withAlpha = function (s) { return s.replace(/rgb\(([^()]*)\)/, 'rgba($1, 1)'); };
            if (/rgba\(/.test(x) !== /rgba\(/.test(y)) { x = withAlpha(x); y = withAlpha(y); }
            /* (between two colors: premultiplied by their alphas, the same mix then on both) */
            var cre = /^rgba\(([^()]*)\)/, cx = cre.exec(x), cy = cre.exec(y);
            if (cx && cy && how(1, 1) === 1 && how(0, 0) === 0) {
                var px = cx[1].split(',').map(parseFloat), py = cy[1].split(',').map(parseFloat);
                if (px.length === 4 && py.length === 4) {
                    /* (the alpha clamped first, the channels over it) */
                    var al = Math.max(0, Math.min(1, how(px[3], py[3]))), ch = [0, 1, 2].map(function (k) {
                        var v = how(px[k] * px[3], py[k] * py[3]);
                        return al > 0 ? Math.max(0, Math.min(255, Math.round(v / al))) : 0;
                    });
                    var mixed = al >= 1 ? 'rgb(' + ch.join(', ') + ')' : 'rgba(' + ch.join(', ') + ', ' + fmt(al) + ')';
                    x = x.replace(cre, mixed);
                    y = y.replace(cre, mixed);
                }
            }
            if (prop === 'text-shadow') { x = x.replace(' 0px 0px 0px 0px', ' 0px 0px 0px'); y = y.replace(' 0px 0px 0px 0px', ' 0px 0px 0px'); }
            var v = combine(prop, x, y, how);
            if (v === null) return null;
            /* (a blur is never negative) */
            out.push(v.replace(/^((?:rgba?\([^()]*\)\s+)?-?[\d.e-]+px\s+-?[\d.e-]+px\s+)-[\d.e-]+px/, '$10px'));
        }
        return out.join(', ') || 'none';
    }
    /* filters: function by function, the shorter padded with what does nothing */
    var FILTER_ZERO = { blur: '0px', grayscale: '0', sepia: '0', invert: '0', 'hue-rotate': '0deg',
                        brightness: '1', contrast: '1', saturate: '1', opacity: '1', 'drop-shadow': 'rgba(0, 0, 0, 0) 0px 0px 0px' };
    function filterList(text) {
        var out = [], re = /([a-zA-Z-]+)\s*\(((?:[^()]|\((?:[^()]|\([^()]*\))*\))*)\)/g, m;
        if (text === 'none') return out;
        while ((m = re.exec(text))) {
            var name = m[1].toLowerCase(), arg = m[2].trim();
            if (name !== 'drop-shadow' && name !== 'hue-rotate' && name !== 'blur' && name !== 'url') {
                if (!arg) arg = name in FILTER_ZERO ? (FILTER_ZERO[name] === '0' ? '1' : FILTER_ZERO[name]) : arg;
                else if (/%$/.test(arg)) arg = fmt(parseFloat(arg) / 100);
            } else if (!arg && (name === 'blur' || name === 'hue-rotate')) {
                arg = FILTER_ZERO[name];
            }
            /* (angles in one unit, to go between) */
            if (name === 'hue-rotate') {
                var hm = /^([-+]?[\d.]+(?:e[-+]?\d+)?)(grad|rad|turn)$/i.exec(arg);
                if (hm) arg = fmt(+hm[1] * (hm[2].toLowerCase() === 'grad' ? 0.9 : hm[2].toLowerCase() === 'turn' ? 360 : 180 / Math.PI)) + 'deg';
            }
            /* (a shadow with no blur: of none, to go against one with) */
            var nob = false;
            if (name === 'drop-shadow') {
                var lens = arg.match(/-?[\d.]+(?:e[-+]?\d+)?px/g);
                if (lens && lens.length === 2) { arg = arg.replace(lens[1], lens[1] + ' 0px'); nob = true; }
            }
            out.push({ n: name, a: arg, nob: nob });
        }
        return out;
    }
    function filterInterpolate(prop, a, b, how) {
        if (/url\(/.test(a) || /url\(/.test(b)) return null;
        var la = filterList(a), lb = filterList(b), n = Math.max(la.length, lb.length), out = [];
        for (var i = 0; i < n; i++) {
            var x = la[i], y = lb[i];
            if (x && y && x.n !== y.n) return null;
            var name = (x || y).n;
            var fa = x ? x.a : FILTER_ZERO[name], fb = y ? y.a : FILTER_ZERO[name];
            /* (rgb() against rgba(): the same count of numbers) */
            if (name === 'drop-shadow' && /rgba\(/.test(fa) !== /rgba\(/.test(fb)) {
                var fAlpha = function (s) { return s.replace(/rgb\(([^()]*)\)/, 'rgba($1, 1)'); };
                fa = fAlpha(fa); fb = fAlpha(fb);
            }
            /* (two shadow colors: premultiplied by their alphas, as box-shadow's) */
            if (name === 'drop-shadow' && typeof how === 'function' && how(1, 1) === 1 && how(0, 0) === 0) {
                var dre = /^rgba\(([^()]*)\)/, dx = dre.exec(fa), dy = dre.exec(fb);
                if (dx && dy) {
                    var qx = dx[1].split(',').map(parseFloat), qy = dy[1].split(',').map(parseFloat);
                    if (qx.length === 4 && qy.length === 4) {
                        var dal = Math.max(0, Math.min(1, how(qx[3], qy[3]))), dch = [0, 1, 2].map(function (k) {
                            var dv = how(qx[k] * qx[3], qy[k] * qy[3]);
                            return dal > 0 ? Math.max(0, Math.min(255, Math.round(dv / dal))) : 0;
                        });
                        var dmix = dal >= 1 ? 'rgb(' + dch.join(', ') + ')' : 'rgba(' + dch.join(', ') + ', ' + fmt(dal) + ')';
                        fa = fa.replace(dre, dmix);
                        fb = fb.replace(dre, dmix);
                    }
                }
            }
            var v = combine(prop, fa, fb, how);
            if (v === null) return null;
            /* (a blur is never negative, and none needn't be said) */
            if (name === 'drop-shadow') {
                v = v.replace(/^((?:rgba?\([^()]*\)\s+)?-?[\d.e-]+px\s+-?[\d.e-]+px\s+)-[\d.e-]+px/, '$10px');
                /* (a zero blur goes unsaid, but at an end that said it) */
                var tt_ = typeof how === 'function' ? how(0, 1) : 0.5;
                var keep_ = (tt_ === 0 && (!x || !x.nob)) || (tt_ === 1 && (!y || !y.nob));
                if (!keep_) v = v.replace(/^((?:rgba?\([^()]*\)\s+)?-?[\d.e-]+px\s+-?[\d.e-]+px)\s+0px$/, '$1');
            }
            if (name !== 'hue-rotate' && name !== 'drop-shadow') {
                var fn = parseFloat(v);
                if (fn < 0) v = v.replace(/^-?[\d.]+/, '0');
                else if (fn > 1 && (name === 'sepia' || name === 'grayscale' || name === 'opacity' || name === 'invert')) v = '1';
            }
            out.push(name + '(' + v + ')');
        }
        return out.join(' ') || 'none';
    }
    /* ---- path(): as absolute commands, number by number ---- */
    var PATH_ARGS = { M: 2, L: 2, H: 1, V: 1, C: 6, S: 4, Q: 4, T: 2, A: 7, Z: 0 };
    function pathAbsolute(d) {
        var re = /([a-zA-Z])|([-+]?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?)/g, m, toks = [];
        while ((m = re.exec(d))) toks.push(m[1] ? m[1] : parseFloat(m[2]));
        var out = [], i = 0, cx = 0, cy = 0, sx = 0, sy = 0;
        while (i < toks.length) {
            var c = toks[i++];
            if (typeof c !== 'string') return null;
            var up = c.toUpperCase(), rel = c !== up, nargs = PATH_ARGS[up];
            if (nargs === undefined) return null;
            if (!nargs) { out.push({ c: 'Z', a: [] }); cx = sx; cy = sy; continue; }
            var first = true;
            do {
                var a = toks.slice(i, i + nargs);
                if (a.length < nargs || a.some(function (x) { return typeof x !== 'number'; })) return null;
                i += nargs;
                var cmd = first ? up : (up === 'M' ? 'L' : up);
                first = false;
                if (rel) {
                    if (cmd === 'H') a[0] += cx;
                    else if (cmd === 'V') a[0] += cy;
                    else if (cmd === 'A') { a[5] += cx; a[6] += cy; }
                    else for (var k = 0; k < a.length; k += 2) { a[k] += cx; a[k + 1] += cy; }
                }
                if (cmd === 'H') cx = a[0];
                else if (cmd === 'V') cy = a[0];
                else { cx = a[a.length - 2]; cy = a[a.length - 1]; }
                if (cmd === 'M') { sx = cx; sy = cy; }
                out.push({ c: cmd, a: a });
            } while (i < toks.length && typeof toks[i] === 'number');
        }
        return out;
    }
    var PATH_FN = /^\s*path\(\s*(?:(nonzero|evenodd)\s*,\s*)?["']([^"']*)["']\s*\)\s*$/i;
    function pathInterpolate(a, b, t) {
        var ma = PATH_FN.exec(a), mb = PATH_FN.exec(b);
        if (!ma || !mb) return null;
        if ((ma[1] || 'nonzero').toLowerCase() !== (mb[1] || 'nonzero').toLowerCase()) return null;
        var pa = pathAbsolute(ma[2]), pb = pathAbsolute(mb[2]);
        if (!pa || !pb || pa.length !== pb.length) return null;
        var parts = [];
        for (var i = 0; i < pa.length; i++) {
            if (pa[i].c !== pb[i].c) return null;
            var nums = pa[i].a.map(function (x, k) {
                var v = x + (pb[i].a[k] - x) * t;
                /* (an arc's flags: set where they aren't both clear) */
                if (pa[i].c === 'A' && (k === 3 || k === 4)) return v > 0 ? 1 : 0;
                return fmt(v);
            });
            parts.push(pa[i].c + (nums.length ? ' ' + nums.join(' ') : ''));
        }
        return 'path(' + (ma[1] ? ma[1].toLowerCase() + ', ' : '') + '"' + parts.join(' ') + '")';
    }
    /* ---- inset(), rect() and xywh(): as inset() ---- */
    function lpParse(t) {
        var out = { px: 0, pct: 0 };
        var re = /([-+]?\s*(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?)(%|px)?/g, m, s = String(t);
        while ((m = re.exec(s))) {
            var v = parseFloat(m[1].replace(/\s+/g, ''));
            if (m[2] === '%') { out.pct += v; out.has = true; } else out.px += v;
        }
        return out;
    }
    /* (a percentage's zero where one was written) */
    function lpText(v) {
        if (!v.pct && !v.px && v.zeroPct) return '0%';
        if (!v.pct) return fmt(v.px) + 'px';
        if (!v.px) return fmt(v.pct) + '%';
        return 'calc(' + fmt(v.pct) + '% ' + (v.px < 0 ? '- ' : '+ ') + fmt(Math.abs(v.px)) + 'px)';
    }
    function from100(v) { return { px: -v.px, pct: 100 - v.pct, has: true }; }
    /* (an inset's side: a percentage that came to 0 kept as 0%; at an end, as
     * the value computes, beside its length too) */
    function sideText(v, keep) {
        if (!v.pct && (v.has || v.zeroPct)) {
            if (!v.px) return '0%';
            if (keep) return 'calc(0% ' + (v.px < 0 ? '- ' : '+ ') + fmt(Math.abs(v.px)) + 'px)';
        }
        return lpText(v);
    }
    var BOX_AFTER = /\s+(border-box|padding-box|content-box|margin-box|fill-box|stroke-box|view-box)\s*$/;
    function insetParts(text) {
        var m = /^\s*(inset|rect|xywh)\(((?:[^()]|\([^()]*\))*)\)\s*$/i.exec(text);
        if (!m) return null;
        var fn = m[1].toLowerCase(), body = m[2], round = '';
        var ri = body.search(/\bround\b/);
        if (ri >= 0) { round = body.slice(ri).trim(); body = body.slice(0, ri); }
        var a = tfArgs(body.trim());
        var auto = function (x, dflt) { return /^auto$/i.test(x) ? dflt : lpParse(x); };
        var box;
        if (fn === 'inset') {
            var p = a.map(lpParse);
            box = [p[0], p.length > 1 ? p[1] : p[0], p.length > 2 ? p[2] : p[0], p.length > 3 ? p[3] : (p.length > 1 ? p[1] : p[0])];
        } else if (fn === 'rect') {
            var Z = { px: 0, pct: 0, zeroPct: true }, F = { px: 0, pct: 100 };
            box = [auto(a[0], Z), from100(auto(a[1], F)), from100(auto(a[2], F)), auto(a[3], Z)];
        } else {
            var x = lpParse(a[0]), y = lpParse(a[1]), w = lpParse(a[2]), h = lpParse(a[3]);
            var rr = 100 - x.pct - w.pct, bb = 100 - y.pct - h.pct;
            /* (percentages that cancel: a length alone, as simplified) */
            box = [y, { px: -x.px - w.px, pct: rr, has: Math.abs(rr) > 1e-9 }, { px: -y.px - h.px, pct: bb, has: Math.abs(bb) > 1e-9 }, x];
        }
        return { box: box, round: round };
    }
    /* (an inset's corner radii: all eight, as border-radius spreads them) */
    function roundEight(r) {
        var s = String(r || '').replace(/^\s*round\s*/i, '').trim();
        if (!s) return ['0px', '0px', '0px', '0px', '0px', '0px', '0px', '0px'];
        var halves = s.split('/'), four = function (t) {
            var w = tfArgs(t.trim());
            if (!w.length || w.length > 4) return null;
            if (w.length === 1) w = [w[0], w[0], w[0], w[0]];
            else if (w.length === 2) w = [w[0], w[1], w[0], w[1]];
            else if (w.length === 3) w = [w[0], w[1], w[2], w[1]];
            return w;
        };
        var h = four(halves[0]), v = halves.length > 1 ? four(halves[1]) : h;
        return h && v ? h.concat(v) : null;
    }
    function roundText(e) {
        var short = function (w) {
            w = w.slice();
            if (w[3] === w[1]) { w.pop(); if (w[2] === w[0]) { w.pop(); if (w[1] === w[0]) w.pop(); } }
            return w.join(' ');
        };
        var h = e.slice(0, 4), v = e.slice(4);
        if (e.every(function (x) { return /^-?0(px|%)?$/.test(x); })) return '';
        return ' round ' + short(h) + (h.join() === v.join() ? '' : ' / ' + short(v));
    }
    function roundMix(ra, rb, t) {
        var ea = roundEight(ra), eb = roundEight(rb);
        if (!ea || !eb) return null;
        var out = [];
        for (var i = 0; i < 8; i++) {
            var m = lpMixText(lpMix(lpParse(ea[i]), lpParse(eb[i]), t));
            if (/^-[\d.]/.test(m)) m = '0px';
            out.push(m);
        }
        return roundText(out);
    }
    function insetInterpolate(a, b, t, prop) {
        var boxA = BOX_AFTER.exec(a), boxB = BOX_AFTER.exec(b);
        if (boxA || boxB) {
            if (!boxA || !boxB || boxA[1] !== boxB[1]) return null;
            var inner = insetInterpolate(a.slice(0, boxA.index), b.slice(0, boxB.index), t, prop);
            return inner === null ? null : inner + ' ' + boxA[1];
        }
        var pa = insetParts(a), pb = insetParts(b);
        if (!pa || !pb) return null;
        var l = function (x, y) { return { px: x.px + (y.px - x.px) * t, pct: x.pct + (y.pct - x.pct) * t, has: x.has || x.zeroPct || y.has || y.zeroPct }; };
        /* (rect() and xywh() stay what they are, against their own kind) */
        var fa = /^\s*(rect|xywh)\(/i.exec(a), fb = /^\s*(rect|xywh)\(/i.exec(b);
        if (prop !== 'shape-outside' && fa && fb && fa[1].toLowerCase() === fb[1].toLowerCase() && !/\bauto\b/i.test(a + b)) {
            var args = function (s) { return tfArgs(s.slice(s.indexOf('(') + 1, s.lastIndexOf(')')).split(/\bround\b/)[0].trim()); };
            var xa = args(a), xb = args(b);
            var rr = '';
            if (pa.round || pb.round) {
                var r0 = combine('clip-path', pa.round || 'round 0px', pb.round || 'round 0px', function (x, y) { return finish('clip-path', x + (y - x) * t); });
                if (r0 === null) return null;
                if (!/^round -?0(px)?$/.test(r0)) rr = ' ' + r0;
            }
            return fa[1].toLowerCase() + '(' + xa.map(function (x, i) { return lpMixText(lpMix(lpParse(x), lpParse(xb[i]), t)); }).join(' ') + rr + ')';
        }
        /* (at an end: that end's own sides, as it computes) */
        var v = pa.box.map(function (x, i) { return t === 0 ? sideText(x, true) : t === 1 ? sideText(pb.box[i], true) : sideText(l(x, pb.box[i]), false); });
        var txt = v[1] === v[0] && v[2] === v[0] && v[3] === v[0] ? v[0] : v.join(' ');
        var rv = '';
        if (pa.round || pb.round) {
            var rm = roundMix(pa.round, pb.round, t);
            if (rm === null) return null;
            rv = rm;
        }
        return 'inset(' + txt + rv + ')';
    }
    /* ---- shape(): a list of commands, each number by number ---- */
    function shapeWords(t) {
        var out = [], d = 0, cur = '';
        for (var i = 0; i < t.length; i++) {
            var c = t[i];
            if (c === '(') d++; else if (c === ')') d--;
            if (!d && /\s/.test(c)) { if (cur) out.push(cur); cur = ''; } else cur += c;
        }
        if (cur) out.push(cur);
        return out;
    }
    function shapeParts(text) {
        var m = /^\s*shape\(([\s\S]*)\)\s*$/i.exec(text);
        if (!m) return null;
        var parts = splitTop(m[1]), out = { rule: '', from: null, cmds: [] };
        var head = shapeWords(parts[0]);
        if (head[0] === 'nonzero' || head[0] === 'evenodd') out.rule = head.shift();
        if (head[0] !== 'from' || head.length !== 3) return null;
        out.from = [lpParse(head[1]), lpParse(head[2])];
        for (var i = 1; i < parts.length; i++) {
            var w = shapeWords(parts[i]), c = { op: w[0], by: w[1] === 'by', pts: [] };
            if (c.op === 'close') { out.cmds.push(c); continue; }
            var k = 2;
            if (c.op === 'hline' || c.op === 'vline') c.pts.push(lpParse(w[k]));
            else if (c.op === 'line') c.pts.push(lpParse(w[k]), lpParse(w[k + 1]));
            else if (c.op === 'curve' || c.op === 'smooth') {
                c.pts.push(lpParse(w[k]), lpParse(w[k + 1]));
                k += 2;
                c.anchors = [];
                c.ctrl = 0;
                while (k < w.length) {
                    if (w[k] === 'with' || w[k] === '/') {
                        c.pts.push(lpParse(w[k + 1]), lpParse(w[k + 2]));
                        c.ctrl++;
                        k += 3;
                        var anchor = c.by ? 'start' : 'origin';
                        if (w[k] === 'from') { anchor = w[k + 1]; k += 2; }
                        c.anchors.push(anchor);
                    } else return null;
                }
            } else if (c.op === 'arc') {
                c.pts.push(lpParse(w[k]), lpParse(w[k + 1]));
                k += 2;
                if (w[k] !== 'of') return null;
                k++;
                c.pts.push(lpParse(w[k]));
                c.one = true;
                k++;
                if (k < w.length && !/^(cw|ccw|large|small|rotate)$/.test(w[k])) { c.pts.push(lpParse(w[k])); c.one = false; k++; }
                else c.pts.push(c.pts[c.pts.length - 1]);
                c.cw = 0; c.large = 0; c.rot = 0;
                while (k < w.length) {
                    if (w[k] === 'cw') c.cw = 1;
                    else if (w[k] === 'large') c.large = 1;
                    else if (w[k] === 'rotate') { k++; c.rot = parseFloat(w[k]); if (/rad$/.test(w[k])) c.rot *= 180 / Math.PI; else if (/turn$/.test(w[k])) c.rot *= 360; else if (/grad$/.test(w[k])) c.rot *= 0.9; }
                    k++;
                }
            } else return null;
            out.cmds.push(c);
        }
        return out;
    }
    /* A path as the commands it comes to, relative ones staying so. */
    function pathAsShape(text) {
        var m = PATH_FN.exec(text);
        if (!m) return null;
        var re = /([a-zA-Z])|([-+]?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?)/g, g, toks = [];
        while ((g = re.exec(m[2]))) toks.push(g[1] ? g[1] : parseFloat(g[2]));
        var out = { rule: m[1] ? m[1].toLowerCase() : '', from: null, cmds: [] }, i = 0, letter = '';
        var px = function (v) { return { px: v, pct: 0 }; };
        var take = function (n) { var a = toks.slice(i, i + n); i += n; return a.map(px); };
        while (i < toks.length) {
            if (typeof toks[i] === 'string') letter = toks[i++];
            var L = letter.toUpperCase(), by = letter !== L, p;
            if (L === 'Z') { out.cmds.push({ op: 'close', by: false, pts: [] }); continue; }
            if (L === 'M' && !out.from) { p = take(2); out.from = p; letter = by ? 'l' : 'L'; continue; }
            if (L === 'L' || L === 'M') out.cmds.push({ op: 'line', by: by, pts: take(2) });
            else if (L === 'H') out.cmds.push({ op: 'hline', by: by, pts: take(1) });
            else if (L === 'V') out.cmds.push({ op: 'vline', by: by, pts: take(1) });
            else if (L === 'C') { p = take(6); out.cmds.push({ op: 'curve', by: by, ctrl: 2, anchors: by ? ['start', 'start'] : ['origin', 'origin'], pts: [p[4], p[5], p[0], p[1], p[2], p[3]] }); }
            else if (L === 'Q') { p = take(4); out.cmds.push({ op: 'curve', by: by, ctrl: 1, anchors: [by ? 'start' : 'origin'], pts: [p[2], p[3], p[0], p[1]] }); }
            else if (L === 'S') { p = take(4); out.cmds.push({ op: 'smooth', by: by, ctrl: 1, anchors: [by ? 'start' : 'origin'], pts: [p[2], p[3], p[0], p[1]] }); }
            else if (L === 'T') { p = take(2); out.cmds.push({ op: 'smooth', by: by, ctrl: 0, anchors: [], pts: [p[0], p[1]] }); }
            else if (L === 'A') {
                var a = toks.slice(i, i + 7);
                i += 7;
                out.cmds.push({ op: 'arc', by: by, one: false, cw: a[4] ? 1 : 0, large: a[3] ? 1 : 0, rot: a[2], pts: [px(a[5]), px(a[6]), px(a[0]), px(a[1])] });
            } else return null;
        }
        return out.from ? out : null;
    }
    function lpMix(x, y, t) { return { px: x.px + (y.px - x.px) * t, pct: x.pct + (y.pct - x.pct) * t, has: x.has || y.has }; }
    /* (a zero stays a percentage where one was in it) */
    function lpMixText(v) { return !v.pct && !v.px && v.has ? '0%' : lpText(v); }
    function shapeText(s, pts) {
        return 'shape(' + (s.rule && s.rule !== 'nonzero' ? s.rule + ' ' : '') + 'from ' + lpMixText(s.from[0]) + ' ' + lpMixText(s.from[1]) + s.cmds.map(function (c) {
            var o = ', ' + c.op;
            if (c.op === 'close') return o;
            o += c.by ? ' by ' : ' to ';
            var p = c.pts.map(lpMixText);
            if (c.op === 'hline' || c.op === 'vline') return o + p[0];
            o += p[0] + ' ' + p[1];
            if (c.op === 'line') return o;
            if (c.op === 'arc') {
                o += ' of ' + p[2];
                if (!(c.one && p[2] === p[3])) o += ' ' + p[3];
                if (c.cw) o += ' cw';
                if (c.large) o += ' large';
                if (c.rot) o += ' rotate ' + fmt(c.rot) + 'deg';
                return o;
            }
            var dflt = c.by ? 'start' : 'origin';
            for (var q = 0; q < c.ctrl; q++) {
                o += (q ? ' / ' : ' with ') + p[2 + 2 * q] + ' ' + p[3 + 2 * q];
                if (c.anchors[q] !== dflt) o += ' from ' + c.anchors[q];
            }
            return o;
        }).join('') + ')';
    }
    function shapeInterpolate(a, b, t) {
        var isA = /^\s*shape\(/i.test(a), isB = /^\s*shape\(/i.test(b);
        if (!isA && !isB) return null;
        var x = isA ? shapeParts(a) : pathAsShape(a), y = isB ? shapeParts(b) : pathAsShape(b);
        if (!x || !y || (x.rule || 'nonzero') !== (y.rule || 'nonzero') || x.cmds.length !== y.cmds.length) return null;
        var out = { rule: x.rule, from: [lpMix(x.from[0], y.from[0], t), lpMix(x.from[1], y.from[1], t)], cmds: [] };
        for (var i = 0; i < x.cmds.length; i++) {
            var c = x.cmds[i], d = y.cmds[i];
            if (c.op !== d.op || c.by !== d.by || c.pts.length !== d.pts.length) return null;
            if (c.anchors && c.anchors.join() !== d.anchors.join()) return null;
            var m = { op: c.op, by: c.by, pts: c.pts.map(function (p, k) { return lpMix(p, d.pts[k], t); }), anchors: c.anchors, ctrl: c.ctrl };
            if (c.op === 'arc') {
                m.one = c.one && d.one;
                m.cw = c.cw + (d.cw - c.cw) * t > 0 ? 1 : 0;
                m.large = c.large + (d.large - c.large) * t > 0 ? 1 : 0;
                m.rot = c.rot + (d.rot - c.rot) * t;
            }
            out.cmds.push(m);
        }
        return shapeText(out);
    }
    /* ---- gap rules: a list, its repeat()s written out; repeat(auto) stays in its place ---- */
    function ruleExpand(text) {
        var items = [], auto = null;
        splitTop(text).forEach(function (w) {
            var m = /^repeat\(\s*(\d+|auto)\s*,([\s\S]*)\)$/i.exec(w.trim());
            if (!m) { items.push(w.trim()); return; }
            var kids = splitTop(m[2]).map(function (x) { return x.trim(); });
            if (m[1].toLowerCase() === 'auto') { auto = { at: items.length, kids: kids }; return; }
            for (var i = 0; i < parseInt(m[1], 10); i++) items.push.apply(items, kids);
        });
        return { items: items, auto: auto };
    }
    function ruleInterpolate(prop, a, b, t) {
        var x = ruleExpand(a), y = ruleExpand(b), one = function (p, q) { return p === q ? p : interpolate(prop, p, q, t); };
        if (!x.auto && !y.auto) {
            if (x.items.length === 1 && y.items.length === 1) return null;
            var n = x.items.length * y.items.length / gcd(x.items.length, y.items.length), out = [];
            for (var i = 0; i < n; i++) out.push(one(x.items[i % x.items.length], y.items[i % y.items.length]));
            return out.join(', ');
        }
        if (!x.auto || !y.auto || x.auto.at !== y.auto.at || x.items.length !== y.items.length) return null;
        var res = x.items.map(function (p, k) { return one(p, y.items[k]); });
        var nk = x.auto.kids.length * y.auto.kids.length / gcd(x.auto.kids.length, y.auto.kids.length), kids = [];
        for (var q = 0; q < nk; q++) kids.push(one(x.auto.kids[q % x.auto.kids.length], y.auto.kids[q % y.auto.kids.length]));
        res.splice(x.auto.at, 0, 'repeat(auto, ' + kids.join(', ') + ')');
        return res.join(', ');
    }
    var RULE_LIST = /^(column|row)-rule-(width|color)$/;
    var SHAPE_PROP = /^(clip-path|shape-outside|offset-path|d)$/;
    /* border-shape: one or two shapes, each with its box. */
    function borderShapes(v) {
        var out = [], s = String(v).trim(), i = 0;
        while (i < s.length) {
            while (s[i] === ' ') i++;
            var o = s.indexOf('(', i);
            if (o < 0) return null;
            var d = 0, j = o;
            for (; j < s.length; j++) { if (s[j] === '(') d++; else if (s[j] === ')' && !--d) break; }
            var shape = s.slice(i, j + 1), rest = /^\s+([a-z-]+-box)\b/.exec(s.slice(j + 1));
            out.push({ fn: s.slice(i, o).toLowerCase(), shape: shape, box: rest ? rest[1] : '' });
            i = j + 1 + (rest ? rest[0].length : 0);
        }
        return out;
    }
    function borderShapeInterpolate(a, b, t) {
        if (a === 'none' || b === 'none') return null;
        var x = borderShapes(a), y = borderShapes(b);
        if (!x || !y) return null;
        var one = function (l) { return l.length === 1 ? [{ fn: l[0].fn, shape: l[0].shape, box: l[0].box || 'half-border-box' }, { fn: l[0].fn, shape: l[0].shape, box: l[0].box || 'half-border-box' }] : l; };
        if (x.length !== y.length) { x = one(x); y = one(y); }
        var out = [];
        for (var k = 0; k < x.length; k++) {
            if (x[k].fn !== y[k].fn || x[k].box !== y[k].box) return null;
            var m = pathInterpolate(x[k].shape, y[k].shape, t);
            if (m === null) m = shapeInterpolate(x[k].shape, y[k].shape, t);
            if (m === null) m = insetInterpolate(x[k].shape, y[k].shape, t, 'clip-path');
            if (m === null) m = combine('clip-path', x[k].shape, y[k].shape, function (p, q) { return p + (q - p) * t; });
            if (m === null) return null;
            out.push(m + (x[k].box ? ' ' + x[k].box : ''));
        }
        return out.join(' ');
    }
    /* (four numbers that are one, or two, as box values come to) */
    function boxCollapse(v) {
        /* (fill, after the numbers) */
        var fill = /\s+fill$/.test(v);
        if (fill) return boxCollapse(v.replace(/\s+fill$/, '')) + ' fill';
        var p = v.split(' ');
        if (p.length !== 4 || /\//.test(v)) return v;
        if (p[3] !== p[1]) return v;
        if (p[2] !== p[0]) return p.slice(0, 3).join(' ');
        if (p[1] !== p[0]) return p.slice(0, 2).join(' ');
        return p[0];
    }
    /* (a z of nothing, when one has it) */
    function originParts(v) { var a = tfArgs(v); if (a.length < 3) a.push('0px'); return a.join(' '); }
    function originTrim(v) { return v.replace(/ -?0(\.0*)?px$/, ''); }
    function ratioParts(v) {
        var m = /^(auto\s+)?\s*([\d.eE+-]+)(?:\s*\/\s*([\d.eE+-]+))?(\s+auto)?\s*$/.exec(v);
        if (!m) return null;
        return { auto: !!(m[1] || m[4]), w: parseFloat(m[2]), h: m[3] === undefined ? 1 : parseFloat(m[3]) };
    }
    /* (rect() without commas, as with) */
    function clipRect(v) {
        return /^rect\([^,]*\)$/.test(v) ? v.replace(/\s+(?=[^\s)])/g, ', ') : v;
    }
    /* grid-template-rows/columns: a track list, as a tree; null if it isn't one. */
    function trackList(s) {
        var i = 0, out = [];
        function ws() { while (i < s.length && /\s/.test(s[i])) i++; }
        function arg() {
            var d = 0, b = i;
            for (; i < s.length; i++) {
                if (s[i] === '(') d++;
                else if (s[i] === ')') { if (!d) break; d--; }
                else if (s[i] === ',' && !d) break;
            }
            return s.slice(b, i).trim();
        }
        for (ws(); i < s.length; ws()) {
            if (s[i] === '[') {
                var e = s.indexOf(']', i);
                if (e < 0) return null;
                out.push({ k: 'names', v: s.slice(i, e + 1).replace(/\s+/g, ' ') });
                i = e + 1;
                continue;
            }
            var m = /^(repeat|minmax|fit-content)\(/i.exec(s.slice(i));
            if (m) {
                i += m[0].length;
                var a = arg(), rest = [];
                while (s[i] === ',') { i++; rest.push(arg()); }
                if (s[i] !== ')') return null;
                i++;
                var fn = m[1].toLowerCase();
                if (fn === 'repeat') {
                    var inner = trackList(rest[0] || '');
                    if (!inner) return null;
                    out.push({ k: 'repeat', n: a, v: inner });
                } else out.push({ k: fn, v: [a].concat(rest) });
                continue;
            }
            var w = /^[^\s()\[\]]+/.exec(s.slice(i));
            if (!w) return null;
            out.push({ k: 'size', v: w[0] });
            i += w[0].length;
        }
        return out;
    }
    function trackSize(a, b, t) {
        var ma = /^(-?[\d.]+(?:e[-+]?\d+)?)(px|%|fr)$/i.exec(a), mb = /^(-?[\d.]+(?:e[-+]?\d+)?)(px|%|fr)$/i.exec(b);
        if (ma && mb && ma[2] === mb[2]) {
            var v = +ma[1] + (+mb[1] - +ma[1]) * t;
            return +Math.max(0, v).toFixed(6) + ma[2];
        }
        /* (a length and a percentage: both, in a calc()) */
        if (ma && mb && ma[2] !== 'fr' && mb[2] !== 'fr') {
            var px = (ma[2] === 'px' ? +ma[1] * (1 - t) : 0) + (mb[2] === 'px' ? +mb[1] * t : 0);
            var pc = (ma[2] === '%' ? +ma[1] * (1 - t) : 0) + (mb[2] === '%' ? +mb[1] * t : 0);
            return 'calc(' + +px.toFixed(6) + 'px + ' + +pc.toFixed(6) + '%)';
        }
        return t < 0.5 ? a : b;
    }
    function trackMix(x, y, t) {
        var out = [];
        for (var i = 0; i < x.length; i++) {
            var p = x[i], q = y[i];
            if (p.k === 'names') { out.push(t < 0.5 ? p.v : q.v); continue; }
            if (p.k === 'repeat') { out.push('repeat(' + p.n + ', ' + trackMix(p.v, q.v, t) + ')'); continue; }
            if (p.k === 'size' && q.k === 'size') { out.push(trackSize(p.v, q.v, t)); continue; }
            if (p.k === q.k) {
                out.push(p.k + '(' + p.v.map(function (u, j) { return trackSize(u, q.v[j], t); }).join(', ') + ')');
                continue;
            }
            var from = t < 0.5 ? p : q;
            out.push(from.k === 'size' ? from.v : from.k + '(' + from.v.join(', ') + ')');
        }
        return out.join(' ');
    }
    /* Same shape: as many tracks, repeats of the same count.  (Line names and
     * each track's kind may differ.) */
    function trackShape(x, y) {
        var tracks = function (l) { return l.filter(function (e) { return e.k !== 'names'; }); };
        var xt = tracks(x), yt = tracks(y);
        if (xt.length !== yt.length) return false;
        for (var i = 0; i < xt.length; i++) {
            if ((xt[i].k === 'repeat') !== (yt[i].k === 'repeat')) return false;
            if (xt[i].k === 'repeat' && (/auto/i.test(xt[i].n) || xt[i].n !== yt[i].n || !trackShape(xt[i].v, yt[i].v))) return false;
        }
        return true;
    }
    function trackAligned(l) {
        var o = [], pend = null;
        l.forEach(function (e) { if (e.k === 'names') pend = e; else { o.push(pend || { k: 'names', v: '' }); o.push(e); pend = null; } });
        o.push(pend || { k: 'names', v: '' });
        return o;
    }
    function trackInterpolate(a, b, t) {
        if (/\b(none|subgrid|masonry)\b/.test(a + ' ' + b)) return null;
        var x = trackList(a), y = trackList(b);
        if (!x || !y || !trackShape(x, y)) return null;
        /* (names in between tracks line up by position: both written or left out) */
        var align = function (l) {
            var o = [], pend = null;
            l.forEach(function (e) { if (e.k === 'names') pend = e; else { o.push(pend || { k: 'names', v: '' }); o.push(e); pend = null; } });
            o.push(pend || { k: 'names', v: '' });
            return o;
        };
        return trackMix(align(x), align(y), t).replace(/\s+/g, ' ').trim();
    }
    /* Added track by track; what won't add stays as the later one says. */
    function trackSizeAdd(a, b) {
        var ma = /^(-?[\d.]+(?:e[-+]?\d+)?)(px|%|fr)$/i.exec(a), mb = /^(-?[\d.]+(?:e[-+]?\d+)?)(px|%|fr)$/i.exec(b);
        if (ma && mb && ma[2] === mb[2]) return +(+ma[1] + +mb[1]).toFixed(6) + ma[2];
        if (ma && mb && ma[2] !== 'fr' && mb[2] !== 'fr') {
            var px = ma[2] === 'px' ? ma : mb, pc = ma[2] === 'px' ? mb : ma;
            return 'calc(' + px[1] + 'px + ' + pc[1] + '%)';
        }
        return b;
    }
    function trackAddList(x, y) {
        var out = [];
        for (var i = 0; i < x.length; i++) {
            var p = x[i], q = y[i];
            if (p.k === 'names') { out.push(q.v || p.v); continue; }
            if (p.k === 'repeat') { out.push('repeat(' + p.n + ', ' + trackAddList(p.v, q.v) + ')'); continue; }
            if (p.k === 'size' && q.k === 'size') { out.push(trackSizeAdd(p.v, q.v)); continue; }
            if (p.k === q.k) { out.push(p.k + '(' + p.v.map(function (u, j) { return trackSizeAdd(u, q.v[j]); }).join(', ') + ')'); continue; }
            out.push(q.k === 'size' ? q.v : q.k + '(' + q.v.join(', ') + ')');
        }
        return out.join(' ');
    }
    function trackAdd(a, b) {
        if (/\b(none|subgrid|masonry)\b/.test(a + ' ' + b)) return null;
        var x = trackList(a), y = trackList(b);
        if (!x || !y || !trackShape(x, y)) return null;
        return trackAddList(trackAligned(x), trackAligned(y)).replace(/\s+/g, ' ').trim();
    }
    var TRACK_PROP = /^grid-template-(rows|columns)$/;
    /* Colors other than sRGB's old forms go in oklab, premultiplied, and stay
     * oklab() (css-color-4 12.1). */
    var COLOR_FN = /\b(?:rgba?|color|oklab|oklch|lab|lch|hsla?|hwb)\((?:[^()]|\([^()]*\))*\)/g;
    function oklabOf(el, c) {
        if (!global.__cyberComputeLength) return null;
        var got = global.__cyberComputeLength(el, 'color-mix(in oklab, ' + c + ')', 'color');
        var m = got && /^oklab\(([-\d.e]+|none) ([-\d.e]+|none) ([-\d.e]+|none)(?: \/ ([\d.e]+|none))?\)/.exec(got);
        if (!m) return null;
        return { l: parseFloat(m[1]) || 0, a: parseFloat(m[2]) || 0, b: parseFloat(m[3]) || 0, al: m[4] === undefined ? 1 : parseFloat(m[4]) || 0 };
    }
    function wideColorPairs(a, b) {
        var x = String(a).match(COLOR_FN), y = String(b).match(COLOR_FN);
        if (!x || !y || x.length !== y.length) return null;
        var wide = function (c) { return !/^(rgba?|hsla?|hwb)\(/.test(c); };
        return x.some(wide) || y.some(wide) ? { x: x, y: y } : null;
    }
    function colorMixOklab(el, c0, c1, t) {
        var p = oklabOf(el, c0), q = oklabOf(el, c1);
        if (!p || !q) return t < 0.5 ? c0 : c1;
        var al = p.al + (q.al - p.al) * t, A = Math.max(0, Math.min(1, al));
        var ch = function (k) { var v = p[k] * p.al + (q[k] * q.al - p[k] * p.al) * t; return al > 0 ? v / al : 0; };
        var L = Math.max(0, Math.min(1, ch('l')));
        var n = function (v) { return +v.toFixed(6); };
        return 'oklab(' + n(L) + ' ' + n(ch('a')) + ' ' + n(ch('b')) + (A < 1 ? ' / ' + n(A) : '') + ')';
    }
    /* superellipse(s) by where its curve crosses the corner's diagonal (css-borders-4). */
    function superHalf(s) {
        if (s === Infinity) return 1;
        if (s === -Infinity) return 0;
        return s >= 0 ? Math.pow(0.5, Math.pow(2, -s)) : 1 - Math.pow(0.5, Math.pow(2, s));
    }
    function superFrom(h) {
        if (h >= 1) return Infinity;
        if (h <= 0) return -Infinity;
        var up = h >= 0.5, v = -Math.log2(Math.log(up ? h : 1 - h) / Math.log(0.5));
        return up ? v : -v;
    }
    function superParam(v) {
        var m = /superellipse\(\s*(-?infinity|-?[\d.e-]+)\s*\)/i.exec(v);
        if (!m) return null;
        return /infinity/i.test(m[1]) ? (m[1][0] === '-' ? -Infinity : Infinity) : parseFloat(m[1]);
    }
    /* (a color in any form as rgb(), through a 2D context's fillStyle) */
    var colorCtx = null;
    function anyColorRgb(v) {
        try {
            if (!colorCtx) colorCtx = global.document.createElement('canvas').getContext('2d');
            colorCtx.fillStyle = '#010203';
            colorCtx.fillStyle = String(v);
            var h = String(colorCtx.fillStyle);
            if (h === '#010203' && !/^s*#010203s*$/i.test(String(v))) return null;
            var m = /^#([0-9a-f]{2})([0-9a-f]{2})([0-9a-f]{2})$/i.exec(h);
            return m ? 'rgb(' + parseInt(m[1], 16) + ', ' + parseInt(m[2], 16) + ', ' + parseInt(m[3], 16) + ')' : h;
        } catch (e) { return null; }
    }
    function rgbaOf(v) {
        var m = /^\s*rgba?\(\s*([-\d.]+),\s*([-\d.]+),\s*([-\d.]+)(?:,\s*([-\d.]+))?\s*\)\s*$/.exec(String(v));
        return m ? [+m[1], +m[2], +m[3], m[4] === undefined ? 1 : +m[4]] : null;
    }
    /* offset-rotate: whether it follows the path, and the angle over that. */
    var IMAGE_PROP = /^(background-image|list-style-image)$/;
    function offsetRotateParts(v) {
        var m = /^(?:(auto|reverse)\s*)?([^\s]*?)(?:\s*(auto|reverse))?$/i.exec(String(v).trim());
        if (!m) return null;
        var kw = (m[1] || m[3] || '').toLowerCase(), deg = 0;
        if (m[2]) {
            var n = /^(-?[\d.]+(?:e[-+]?\d+)?)(deg|grad|rad|turn)$/i.exec(m[2]);
            if (!n) return null;
            var u = n[2].toLowerCase();
            deg = parseFloat(n[1]) * (u === 'deg' ? 1 : u === 'grad' ? 0.9 : u === 'rad' ? 180 / Math.PI : 360);
        }
        return { flag: !!kw, deg: deg + (kw === 'reverse' ? 180 : 0) };
    }
    /* (as it computes: reverse is auto and half a turn, angles in degrees) */
    function offsetRotateText(p) {
        var d = +p.deg.toFixed(4);
        return p.flag ? (d ? 'auto ' + fmt(d) + 'deg' : 'auto') : fmt(d) + 'deg';
    }
    /* (a position's words as what they come to: a percentage and a length on each axis) */
    var POS_PROP = /^(object-position|offset-anchor|offset-position|transform-origin|perspective-origin)$/;
    function posWords(v) {
        var out = [], d = 0, cur = '';
        String(v).split('').forEach(function (c) {
            if (c === '(') d++;
            if (c === ')') d--;
            if (c === ' ' && !d) { if (cur) out.push(cur); cur = ''; } else cur += c;
        });
        if (cur) out.push(cur);
        return out;
    }
    function posNormal(v, prop) {
        var w = posWords(v), z = '';
        if (!w.length || !/\b(left|right|top|bottom|center)\b/i.test(v)) return v;
        if (prop === 'transform-origin' && w.length === 3) z = ' ' + w.pop();
        var isK = function (s) { return /^(left|right|top|bottom|center)$/i.test(s); };
        var X = /^(left|right)$/i, Y = /^(top|bottom)$/i;
        var edge = function (k, off) {
            var l = off ? lpParse(off) : { px: 0, pct: 0 };
            if (/^center$/i.test(k)) return { px: 0, pct: 50 };
            return /^(right|bottom)$/i.test(k) ? from100(l) : l;
        };
        var x = { px: 0, pct: 50 }, y = { px: 0, pct: 50 };
        if (w.length === 1) {
            if (Y.test(w[0])) y = edge(w[0]);
            else if (isK(w[0])) x = edge(w[0]);
            else return v;
        } else if (w.length === 2) {
            var sw = Y.test(w[0]) || X.test(w[1]);
            var wx = sw ? w[1] : w[0], wy = sw ? w[0] : w[1];
            x = isK(wx) ? edge(wx) : lpParse(wx);
            y = isK(wy) ? edge(wy) : lpParse(wy);
        } else {
            /* (each edge with its offset) */
            for (var i = 0; i < w.length; i++) {
                if (!isK(w[i])) continue;
                var off = i + 1 < w.length && !isK(w[i + 1]) ? w[i + 1] : '';
                if (X.test(w[i])) x = edge(w[i], off);
                else if (Y.test(w[i])) y = edge(w[i], off);
                else if (!off && i === 0 && Y.test(w[i + 1])) x = edge(w[i]);
                else if (!off) y = edge(w[i]);
            }
        }
        x.zeroPct = y.zeroPct = true;
        return lpText(x) + ' ' + lpText(y) + z;
    }
    /* (these change all at once) */
    var DISCRETE = /^(overflow-clip-margin|mask-border-source|border-image-source|list-style-image|background-image|mask-image|counter-increment|counter-reset|counter-set|grid-(area|row|column)(-start|-end)?|grid-auto-(rows|columns)|initial-letter|list-style)$/;
    /* (stroke-dasharray's lengths: each with its unit; null: none, or not a list of them) */
    function dashList(v) {
        v = String(v).trim();
        if (!v || v === 'none') return null;
        var out = [], ok = true;
        v.split(/[\s,]+/).forEach(function (w) {
            var m = /^([-+]?(?:\d+\.?\d*|\.\d+)(?:e[-+]?\d+)?)([a-z%]*)$/i.exec(w);
            if (!m) { ok = false; return; }
            /* (a zero's px says nothing: a 0 is serialized 0px whatever it was) */
            out.push({ n: +m[1], u: m[2].toLowerCase() === 'px' ? '' : m[2].toLowerCase(), raw: +m[1] === 0 && m[2].toLowerCase() === 'px' ? '' : m[2] });
        });
        return ok && out.length ? out : null;
    }
    function gcd(x, y) { while (y) { var t = y; y = x % y; x = t; } return x; }
    function interpolate(prop, a, b, t) {
        if (DISCRETE.test(prop)) return t < 0.5 ? a : b;
        /* (stroke-dasharray: the two lists repeated to the same length, each pair of lengths interpolated, none below
         * nothing; lengths of different kinds, or none: all at once, SVG 2 13.4.4) */
        if (prop === 'stroke-dasharray') {
            var da = dashList(a), db = dashList(b);
            if (!da || !db) return t < 0.5 ? a : b;
            var len = da.length * db.length / gcd(da.length, db.length), parts = [];
            for (var di = 0; di < len; di++) {
                var x = da[di % da.length], y = db[di % db.length];
                if (x.u !== y.u) return t < 0.5 ? a : b;
                var nv = Math.max(0, x.n + (y.n - x.n) * t);
                var un = y.raw || x.raw;
                if (!un && nv === 0) un = 'px';
                parts.push(fmt(+nv.toFixed(6)) + un);
            }
            return parts.join(' ');
        }
        /* (display to or from none: shown all the way between) */
        if (prop === 'display' && a !== b && (String(a).trim() === 'none' || String(b).trim() === 'none'))
            return String(a).trim() === 'none' ? (t > 0 ? b : a) : (t < 1 ? a : b);
        /* (palettes: a mix of the two between them) */
        if (prop === 'font-palette') {
            if (String(a) === String(b) || t <= 0) return a;
            if (t >= 1) return b;
            if (Math.abs(t - 0.5) < 1e-9) return 'palette-mix(in oklab, ' + a + ', ' + b + ')';
            return 'palette-mix(' + a + ' ' + fmt(+((1 - t) * 100).toFixed(4)) + '%, ' + b + ' ' + fmt(+(t * 100).toFixed(4)) + '%)';
        }
        /* (the box it would have anyway isn't said) */
        if (prop === 'clip-path' || prop === 'offset-path') {
            a = String(a).replace(/\s+border-box\s*$/, '');
            b = String(b).replace(/\s+border-box\s*$/, '');
        }
        /* (a corner's two radii, each by itself) */
        if (/^border-.*-radius$/.test(prop) && prop !== 'border-radius') {
            var rw = posWords(a), rz = posWords(b);
            if (rw.length !== rz.length && rw.length && rz.length) {
                var rx = combine(prop, rw[0], rz[0], function (x, y) { return Math.max(0, x + (y - x) * t); });
                var ry = combine(prop, rw[1] || rw[0], rz[1] || rz[0], function (x, y) { return Math.max(0, x + (y - x) * t); });
                if (rx === null || ry === null) return t < 0.5 ? a : b;
                return rx === ry ? rx : rx + ' ' + ry;
            }
        }
        /* (how much of each limit) */
        if (prop === 'dynamic-range-limit') {
            var drl = function (v) {
                var o = { standard: 0, constrained: 0, 'no-limit': 0 }, m, re = /(standard|constrained|no-limit)\s*([\d.]+%)?/g, s = String(v), any = 0;
                while ((m = re.exec(s))) { o[m[1]] += m[2] ? parseFloat(m[2]) : 100; any++; }
                return any ? o : null;
            };
            var da = drl(a), db = drl(b);
            if (!da || !db) return t < 0.5 ? a : b;
            var parts = [];
            ['standard', 'constrained', 'no-limit'].forEach(function (k) {
                var w = da[k] + (db[k] - da[k]) * t;
                if (w > 0) parts.push({ k: k, w: w });
            });
            if (!parts.length) return a;
            if (parts.length === 1) return parts[0].k;
            return 'dynamic-range-limit-mix(' + parts.map(function (p) { return p.k + ' ' + fmt(p.w) + '%'; }).join(', ') + ')';
        }
        /* (auto goes between lengths as what it's used as; each side by itself) */
        if (prop === 'text-decoration-inset') {
            var insets = function (v) {
                var w = posWords(v === 'auto' ? '0px' : v);
                return [w[0], w.length > 1 ? w[1] : w[0]];
            };
            if (a === 'auto' && b === 'auto') return a;
            var ia = insets(a), ib = insets(b);
            var ix = combine(prop, ia[0], ib[0], function (x, y) { return x + (y - x) * t; });
            var iy = combine(prop, ia[1], ib[1], function (x, y) { return x + (y - x) * t; });
            if (ix === null || iy === null) return t < 0.5 ? a : b;
            return ix === iy ? ix : ix + ' ' + iy;
        }
        /* (a metric that's the default isn't said) */
        if (prop === 'font-size-adjust') {
            a = String(a).replace(/^ex-height\s+/, '');
            b = String(b).replace(/^ex-height\s+/, '');
        }
        /* (the baseline is where a length starts from) */
        if (prop === 'vertical-align') {
            if (a === 'baseline' && b !== 'baseline' && /[\d)]/.test(b)) a = '0px';
            else if (b === 'baseline' && a !== 'baseline' && /[\d)]/.test(a)) b = '0px';
        }
        if (POS_PROP.test(prop)) { a = posNormal(a, prop); b = posNormal(b, prop); }
        /* (axis by axis, in the order of their tags; the last of a tag counts) */
        if (prop === 'font-variation-settings') {
            var axes = function (v) {
                var o = {}, m, re = /["']([^"']{4})["']\s+(-?[\d.]+(?:e[-+]?\d+)?)/g;
                while ((m = re.exec(String(v)))) o[m[1]] = +m[2];
                return o;
            };
            var ax = axes(a), bx = axes(b), ka = Object.keys(ax).sort(), kb = Object.keys(bx).sort();
            if (!ka.length || ka.join() !== kb.join()) return t < 0.5 ? a : b;
            return ka.map(function (k) { return '"' + k + '" ' + fmt(+(ax[k] + (bx[k] - ax[k]) * t).toFixed(4)); }).join(', ');
        }
        /* (normal is none at all, but at its own end) */
        if (prop === 'letter-spacing' || prop === 'word-spacing') {
            if (a === 'normal' && t === 0) return a;
            if (b === 'normal' && t === 1) return b;
            if (a === 'normal' && b === 'normal') return a;
            if (a === 'normal') a = '0px';
            if (b === 'normal') b = '0px';
        }
        /* (each of its numbers, whole; auto doesn't go between) */
        if (prop === 'hyphenate-limit-chars') {
            var hp = String(a).trim().split(/\s+/), hq = String(b).trim().split(/\s+/), hr = [];
            for (var hi = 0; hi < 3; hi++) {
                var hx = hp[hi] === undefined ? 'auto' : hp[hi], hy = hq[hi] === undefined ? 'auto' : hq[hi];
                if (hx === 'auto' || hy === 'auto') {
                    if (hx !== hy) return t < 0.5 ? a : b;
                    hr.push('auto');
                } else hr.push(String(Math.round(parseFloat(hx) + (parseFloat(hy) - parseFloat(hx)) * t)));
            }
            /* (a count below one is no count: auto, the whole) */
            if (hr.some(function (x) { return x !== 'auto' && +x < 1; })) return 'auto';
            /* (the third as the second, the second auto: each unsaid) */
            if (hr[2] === hr[1]) hr.pop();
            if (hr.length === 2 && hr[1] === 'auto') hr.pop();
            return hr.join(' ');
        }
        /* (visible all the way, but for the very end of hidden) */
        if (prop === 'visibility') {
            if (a === b) return a;
            if (a !== 'visible' && b !== 'visible') return t < 0.5 ? a : b;
            var vp = a === 'visible' ? 1 - t : t;
            return vp > 0 ? 'visible' : (a === 'visible' ? b : a);
        }
        /* (counters don't go between) */
        if (/^counter-/.test(prop)) return t < 0.5 ? a : b;
        if (prop === 'border-shape') {
            var bs = borderShapeInterpolate(a, b, t);
            return bs === null ? (t < 0.5 ? a : b) : bs;
        }
        if (prop === 'offset-rotate') {
            var r0 = offsetRotateParts(a), r1 = offsetRotateParts(b);
            if (!r0 || !r1) return t < 0.5 ? a : b;
            if (r0.flag !== r1.flag) return offsetRotateText(t < 0.5 ? r0 : r1);
            return offsetRotateText({ flag: r0.flag, deg: r0.deg + (r1.deg - r0.deg) * t });
        }
        /* (normal is no slant at all; italic doesn't go between) */
        if (prop === 'font-style') {
            var slant = function (v) {
                v = String(v).trim();
                if (v === 'normal') return 0;
                var m = /^oblique(?:\s+(-?[\d.]+)deg)?$/.exec(v);
                return m ? (m[1] === undefined ? 14 : parseFloat(m[1])) : null;
            };
            var s0 = slant(a), s1 = slant(b);
            if (s0 === null || s1 === null || a === b) return t < 0.5 ? a : b;
            var d = s0 + (s1 - s0) * t;
            d = d < -90 ? -90 : d > 90 ? 90 : d;
            return Math.abs(d) < 1e-4 ? 'normal' : 'oblique ' + fmt(+d.toFixed(4)) + 'deg';
        }
        /* (always the pair, as the reference reads) */
        if (prop === 'border-spacing') {
            var two = function (v) { var p = String(v).trim().split(/\s+/); return p.length === 1 ? p[0] + ' ' + p[0] : v; };
            a = two(a);
            b = two(b);
        }
        if (TRACK_PROP.test(prop)) {
            var tl = lpListMix(a, b, function (x, y) { return x + (y - x) * t; });
            if (tl !== null) return tl;
        }
        /* (a box's values: all four against all four; ex-height goes without saying) */
        if (/^(border-image|mask-border)-(slice|width|outset)$/.test(prop)) {
            var fa = boxFour(a), fb = boxFour(b);
            if (String(a).split(/\s+/).length !== String(b).split(/\s+/).length) {
                var four = combine(prop, fa, fb, function (x, y) { return finish(prop, x + (y - x) * t); });
                if (four !== null) return boxCollapse(four);
            }
        }
        if (prop === 'font-size-adjust') {
            a = String(a).replace(/^ex-height\s+/, '');
            b = String(b).replace(/^ex-height\s+/, '');
        }
        if (RULE_LIST.test(prop) && /,|repeat\(/i.test(String(a) + String(b))) {
            var rl = ruleInterpolate(prop, String(a), String(b), t);
            if (rl !== null) return rl;
        }
        if (a === b) return a;
        /* (scrollbar-color: its thumb and track colors, each as a color is) */
        if (prop === 'scrollbar-color') {
            var CP_ = /rgba?\([^)]*\)/g, pa = String(a).match(CP_), pb = String(b).match(CP_);
            if (pa && pb && pa.length === 2 && pb.length === 2) return interpolate('color', pa[0], pb[0], t) + ' ' + interpolate('color', pa[1], pb[1], t);
            return t < 0.5 ? a : b;
        }
        /* (one color and another, premultiplied; alpha then kept to what alpha can be; a custom property registered as a color too) */
        var regColor = prop.indexOf('--') === 0 && typeof global.__cyberRegisteredSyntax === 'function' && /<color>/.test(global.__cyberRegisteredSyntax(prop) || '');
        if (/(^|-)color$/.test(prop) || regColor) {
            var ca = rgbaOf(a), cb = rgbaOf(b);
            if (regColor) { ca = ca || rgbaOf(anyColorRgb(a)); cb = cb || rgbaOf(anyColorRgb(b)); }
            if (ca && cb) {
                var alpha = ca[3] + (cb[3] - ca[3]) * t, kept = alpha > 1 ? 1 : alpha;
                if (kept <= 0) return 'rgba(0, 0, 0, 0)';
                var ch = [0, 1, 2].map(function (i) {
                    var pv = ca[i] * ca[3] + (cb[i] * cb[3] - ca[i] * ca[3]) * t;
                    return Math.max(0, Math.min(255, Math.round(pv / kept + 0.002)));
                });
                return kept >= 1 ? 'rgb(' + ch.join(', ') + ')' : 'rgba(' + ch.join(', ') + ', ' + fmt(+kept.toFixed(6)) + ')';
            }
        }
        if (/color|shadow|background|border|outline|fill|stroke|caret|accent/.test(prop) && tfEl) {
            var pairs = wideColorPairs(a, b);
            if (pairs) {
                /* (everything but the colors as usual, the colors put back after) */
                var ia = 0, ib = 0;
                var ra = String(a).replace(COLOR_FN, function () { return 'black'; });
                var rb = String(b).replace(COLOR_FN, function () { return 'black'; });
                var mixed = pairs.x.map(function (c, i) { return colorMixOklab(tfEl, c, pairs.y[i], t); });
                var rest = ra === rb ? ra : interpolate(prop, ra, rb, t), k = 0;
                return rest.replace(/\bblack\b|rgb\(0, 0, 0\)/g, function () { return mixed[k++] || 'black'; });
            }
        }
        if (TRACK_PROP.test(prop)) {
            var tr = trackInterpolate(a, b, t);
            return tr === null ? (t < 0.5 ? a : b) : tr;
        }
        if (prop === 'clip') { a = clipRect(a); b = clipRect(b); }
        if (prop === 'translate' || prop === 'rotate' || prop === 'scale') return individualInterpolate(prop, a, b, t);
        var lerpHow = function (x, y) { return x + (y - x) * t; };
        if (SHAPE_PROP.test(prop)) {
            var sh = pathInterpolate(a, b, t);
            if (sh === null) sh = shapeInterpolate(a, b, t);
            if (sh === null) sh = insetInterpolate(a, b, t, prop);
            /* (no rounding is no round at all) */
            if (sh === null && /^\s*polygon\(/i.test(a)) {
                var pg = combine(prop, a, b, lerpHow);
                if (pg !== null) sh = pg.replace(/polygon\(((?:nonzero|evenodd),\s*)?round 0(px)?,\s*/i, 'polygon($1');
            }
            if (sh !== null) return sh;
        }
        if (/^(border-image|mask-border)-(slice|width|outset)$/.test(prop)) {
            var bc = combine(prop, a, b, lerpHow);
            return bc === null ? (t < 0.5 ? a : b) : boxCollapse(bc);
        }
        if (prop === 'transform-origin') {
            var ov = combine(prop, originParts(a), originParts(b), lerpHow);
            return ov === null ? (t < 0.5 ? a : b) : originTrim(ov);
        }
        if (prop === 'aspect-ratio') {
            var q0 = ratioParts(a), q1 = ratioParts(b);
            /* (degenerate ratios and auto on one side alone: no interpolating) */
            if (!q0 || !q1 || q0.auto !== q1.auto || !q0.w || !q0.h || !q1.w || !q1.h) return t < 0.5 ? a : b;
            var la0 = Math.log(q0.w / q0.h), la1 = Math.log(q1.w / q1.h);
            return (q0.auto ? 'auto ' : '') + fmt(Math.exp(la0 + (la1 - la0) * t)) + ' / 1';
        }
        if (REPEATABLE.test(prop)) {
            var rv = repeatableInterpolate(prop, a, b, lerpHow);
            return rv === null ? (t < 0.5 ? a : b) : rv;
        }
        if (prop === 'box-shadow' || prop === 'text-shadow') {
            var sv = shadowInterpolate(prop, a, b, lerpHow);
            return sv === null ? (t < 0.5 ? a : b) : sv;
        }
        if (prop === 'filter' || prop === 'backdrop-filter') {
            var fv = filterInterpolate(prop, a, b, lerpHow);
            return fv === null ? (t < 0.5 ? a : b) : fv;
        }
        if (/^corner-.*-shape$/.test(prop)) {
            a = cornerShape(a);
            b = cornerShape(b);
            var s0 = superParam(a), s1 = superParam(b);
            if (s0 !== null && s1 !== null) {
                var hc = superHalf(s0) + (superHalf(s1) - superHalf(s0)) * t;
                var sv1 = superFrom(hc);
                return 'superellipse(' + (sv1 === Infinity ? 'infinity' : sv1 === -Infinity ? '-infinity' : fmt(+sv1.toFixed(6))) + ')';
            }
        }
        if (prop === 'transform') {
            var tv = tfInterpolate(a, b, t);
            if (tv !== null) return tv;
        }
        if (/^(transform|filter|backdrop-filter)$/.test(prop)) {
            if (a === 'none' && b !== 'none') a = neutralFunctions(b);
            else if (b === 'none' && a !== 'none') b = neutralFunctions(a);
        }
        var v = combine(prop, a, b, function (x, y) { return x + (y - x) * t; });
        return v === null ? (t < 0.5 ? a : b) : v;
    }
    /* (a box's one to four values, all four) */
    function boxFour(v) {
        var fill = /\bfill\b/.test(v), p = String(v).replace(/\bfill\b/, '').trim().split(/\s+/);
        if (p.length === 1) p = [p[0], p[0], p[0], p[0]];
        else if (p.length === 2) p = [p[0], p[1], p[0], p[1]];
        else if (p.length === 3) p = [p[0], p[1], p[2], p[1]];
        return p.join(' ') + (fill ? ' fill' : '');
    }
    /* Track lists of plain lengths and percentages, number by number. */
    function lpListMix(a, b, how) {
        var la = shapeWords(String(a)), lb = shapeWords(String(b));
        if (la.length !== lb.length || !la.length) return null;
        var LP = /^(?:-?[\d.]+(?:e-?\d+)?(?:px|%)|calc\(.*\))$/;
        for (var i = 0; i < la.length; i++) if (!LP.test(la[i]) || !LP.test(lb[i])) return null;
        return la.map(function (x, k) {
            var p = lpParse(x), q = lpParse(lb[k]);
            return lpMixText({ px: how(p.px, q.px), pct: how(p.pct, q.pct), has: p.has || q.has });
        }).join(' ');
    }
    /* accumulate on filters: function by function; what starts at 1 counts from it. */
    function filterAccumulate(prop, under, value) {
        /* (each side in its range first; their sum may leave it) */
        under = filterTidy(under);
        value = filterTidy(value);
        var x = filterList(under === 'none' ? '' : under), y = filterList(value === 'none' ? '' : value), out = [];
        var n = Math.max(x.length, y.length);
        for (var i = 0; i < n; i++) {
            var p = x[i], q = y[i];
            var txt = function (f) { return f.n + '(' + f.a + ')'; };
            if (!p || !q) { out.push(txt(p || q)); continue; }
            if (p.n !== q.n) return value;
            var one = /^(brightness|contrast|opacity|saturate)$/.test(p.n);
            var r = combine(prop, txt(p), txt(q), function (u, v) { return one ? u + v - 1 : u + v; });
            if (r === null) return value;
            out.push(r);
        }
        /* (not in range yet: that comes after going between) */
        return out.join(' ');
    }
    /* (amounts in their ranges) */
    function filterTidy(s) {
        return String(s).replace(/\b(brightness|contrast|saturate|grayscale|invert|opacity|sepia)\(\s*(-?[\d.e+-]+)\s*\)/g, function (all, fn, v) {
            var n = parseFloat(v);
            if (n < 0) n = 0;
            if (/^(grayscale|invert|opacity|sepia)$/.test(fn) && n > 1) n = 1;
            return fn + '(' + fmt(n) + ')';
        });
    }
    /* (smil.js: CSS values interpolated and added as these do) */
    Object.defineProperty(global, '__cyberWAOps', { configurable: true, value: { interpolate: function (p, a, b, t) { return interpolate(p, a, b, t); },
                                                                               add: function (p, u, v, how) { return addValues(p, u, v, how); } } });
    function addValues(prop, under, value, how) {
        /* (stroke-dasharray and what steps are not additive: add and accumulate are replace) */
        if (prop === 'stroke-dasharray' || DISCRETE.test(prop)) return value;
        /* (a size keyword and a length: the keyword's size with the length added; two keywords
         * don't add, the one added is what there is) */
        if (SIZE_PROP.test(prop) && typeof under === 'string' && typeof value === 'string') {
            var sk = function (x) { return SIZE_KEYWORD.test(x) && !/^\s*none\s*$/i.test(x); };
            var lp = function (x) { return /^\s*(-?[\d.]+(px|%)|calc\([^]*\))\s*$/i.test(x); };
            if (sk(under) && sk(value)) return value;
            if (sk(under) && lp(value)) return 'calc-size(' + under.trim() + ', ' + value.trim() + ' + size)';
            /* (a keyword added onto a length: of the block axis, or auto as a minimum or maximum, the keyword alone) */
            if (sk(value) && lp(under) && (/height|block-size/.test(prop) || (/^(min|max)-/.test(prop) && /^\s*auto\s*$/i.test(value)))) return value;
            if (sk(value) && lp(under)) return 'calc-size(' + value.trim() + ', ' + under.trim() + ' + size)';
        }
        /* (two insets: side by side and corner by corner) */
        if (SHAPE_PROP.test(prop) && /^\s*inset\(/i.test(under) && /^\s*inset\(/i.test(value) && !BOX_AFTER.test(under) && !BOX_AFTER.test(value)) {
            var iu = insetParts(under), iv = insetParts(value), eu = roundEight(iu && iu.round), ev = roundEight(iv && iv.round);
            if (iu && iv && eu && ev) {
                var sv = iu.box.map(function (x, k) { return lpText({ px: x.px + iv.box[k].px, pct: x.pct + iv.box[k].pct }); });
                var sr = eu.map(function (x, k) { var p = lpParse(x), q = lpParse(ev[k]); return lpText({ px: p.px + q.px, pct: p.pct + q.pct }); });
                return 'inset(' + sv.join(' ') + roundText(sr) + ')';
            }
        }
        /* (ratios add as their logarithms do: multiplied) */
        if (prop === 'aspect-ratio') {
            var au = ratioParts(under), av = ratioParts(value);
            if (!au || !av || !au.w || !au.h || !av.w || !av.h) return value;
            return (av.auto ? 'auto ' : '') + fmt(+((au.w / au.h) * (av.w / av.h)).toFixed(6)) + ' / 1';
        }
        /* (the angles summed where both follow the path or neither does) */
        if (prop === 'offset-rotate') {
            var ou = offsetRotateParts(under), ov = offsetRotateParts(value);
            if (!ou || !ov) return value;
            return offsetRotateText({ flag: ov.flag, deg: ou.flag === ov.flag ? ou.deg + ov.deg : ov.deg });
        }
        /* (axis by axis; what's only on one side stays) */
        if (prop === 'font-variation-settings') {
            var fva = function (v) {
                var o = {}, m, re = /["']([^"']{4})["']\s+(-?[\d.]+(?:e[-+]?\d+)?)/g;
                while ((m = re.exec(String(v)))) o[m[1]] = +m[2];
                return o;
            };
            var fu = fva(under), fv = fva(value);
            if (!Object.keys(fv).length) return value;
            /* (axes that aren't the same ones: the value alone) */
            if (Object.keys(fu).sort().join() !== Object.keys(fv).sort().join()) return value;
            Object.keys(fv).forEach(function (k) { fu[k] = (fu[k] || 0) + fv[k]; });
            var fk = Object.keys(fu).sort();
            return fk.length ? fk.map(function (k) { return '"' + k + '" ' + fmt(fu[k]); }).join(', ') : 'normal';
        }
        /* (two colors: their premultiplied channels added, alpha at most 1; unclamped till the end, CSS Color 4 addition) */
        if (COLORISH.test(prop) && typeof under === 'string' && typeof value === 'string' && !/[\s,]/.test(under.trim().replace(/\([^()]*\)/g, '')) && !/[\s,]/.test(value.trim().replace(/\([^()]*\)/g, ''))) {
            var cu = rgbaOf(under) || rgbaOf(anyColorRgb(under)), cv = rgbaOf(value) || rgbaOf(anyColorRgb(value));
            if (cu && cv) {
                var A = Math.min(1, cu[3] + cv[3]);
                var ch = function (k) { var p = cu[k] * cu[3] + cv[k] * cv[3]; return A > 0 ? +(p / A).toFixed(4) : 0; };
                return A < 1 ? 'rgba(' + ch(0) + ', ' + ch(1) + ', ' + ch(2) + ', ' + fmt(A) + ')' : 'rgb(' + ch(0) + ', ' + ch(1) + ', ' + ch(2) + ')';
            }
        }
        if (POS_PROP.test(prop)) { under = posNormal(under, prop); value = posNormal(value, prop); }
        /* (the lists repeated to the same length, each item added) */
        if (REPEATABLE.test(prop)) {
            var rl = repeatableInterpolate(prop, under, value, function (x, y) { return x + y; });
            if (rl !== null) return rl;
        }
        if (prop === 'clip') { under = clipRect(under); value = clipRect(value); }
        if (TRACK_PROP.test(prop)) {
            var ts = trackAdd(under, value);
            return ts === null ? value : ts;
        }
        if (prop === 'font-size-adjust') {
            under = String(under).replace(/^ex-height\s+/, '');
            value = String(value).replace(/^ex-height\s+/, '');
            var sa = combine(prop, under, value, function (x, y) { return x + y; });
            if (sa !== null) return sa;
        }
        if ((prop === 'filter' || prop === 'backdrop-filter') && how === 'accumulate') return filterAccumulate(prop, under, value);
        if (/^(border-image|mask-border)-(slice|width|outset)$/.test(prop)) {
            under = boxFour(under);
            value = boxFour(value);
            var ab = combine(prop, under, value, function (x, y) { return x + y; });
            return boxCollapse(ab === null ? value : ab);
        }
        /* (a corner's two radii, the same: one) */
        if (/^border-.*-radius$/.test(prop)) {
            var rr = combine(prop, under, value, function (x, y) { return x + y; });
            if (rr === null) return value;
            var rp = rr.split(' ');
            return rp.length === 2 && rp[0] === rp[1] ? rp[0] : rr;
        }
        if (prop === 'transform-origin') {
            var oa = combine(prop, originParts(under), originParts(value), function (x, y) { return x + y; });
            return oa === null ? value : originTrim(oa);
        }
        if (prop === 'translate' && under !== 'none' && value !== 'none') {
            var ua = translateParts(under), va = translateParts(value), added = [];
            for (var ti = 0; ti < 3; ti++) added.push(combine(prop, ua[ti], va[ti], function (x, y) { return x + y; }));
            if (added.indexOf(null) < 0) return individualInterpolate(prop, added.join(' '), added.join(' ') + ' ', 0.5);
            return value;
        }
        if (prop === 'translate' || prop === 'rotate' || prop === 'scale') {
            if (under === 'none') return value;
            if (value === 'none') return under;
        }
        if (prop === 'scale') {
            var ss = scaleParts(under), sv = scaleParts(value);
            return individualInterpolate(prop, 'none', ss.map(function (x, k) { return fmt(how === 'add' ? x * sv[k] : x + sv[k] - 1); }).join(' '), 0.9999999);
        }
        if (prop === 'rotate') {
            var ru = rotateParts(under), rv = rotateParts(value);
            if (Math.abs(ru.x - rv.x) < 1e-6 && Math.abs(ru.y - rv.y) < 1e-6 && Math.abs(ru.z - rv.z) < 1e-6) return (rv.text ? rv.text + ' ' : '') + fmt(ru.deg + rv.deg) + 'deg';
            return value;
        }
        if (prop === 'transform' || prop === 'filter' || prop === 'backdrop-filter') {
            if (prop === 'transform' && how === 'accumulate') return tfAccumulate(under, value);
            if (how === 'add' || prop === 'transform') {
                if (under === 'none') return value;
                return value === 'none' ? under : under + ' ' + value;
            }
        }
        if (how === 'add' && (prop === 'box-shadow' || prop === 'text-shadow')) {
            if (under === 'none') return value;
            return value === 'none' ? under : under + ', ' + value;
        }
        var v = combine(prop, under, value, function (x, y) { return x + y; });
        return v === null ? value : v;
    }

    /* ---- what a keyframe's value comes to on an element ---- */
    var COLORISH = /color|background|border|outline|shadow|fill|stroke|caret|accent/;
    var RELATIVE = /\b(inherit|initial|unset|revert|revert-layer|currentcolor)\b|var\(|calc\(|min\(|max\(|clamp\(|[\d.](em|rem|ex|ch|[sld]?v(?:w|h|i|b|min|max)|lh|rlh|cap|ic|q|mm|cm|in|pt|pc)\b/i;
    function needsResolving(prop, value) {
        if (/^\s*(unset|initial|inherit|revert|revert-layer)\s*$/i.test(value)) return true;
        /* (what weighs by name, or sizes by name) */
        if (prop === 'font-weight' && /[a-z]/i.test(value)) return true;
        if (prop === 'font-size' && /^\s*[a-z-]+\s*$/i.test(value)) return true;
        if (prop === 'line-height' && /%/.test(value)) return true;
        /* (what a keyword or a left-out color comes to, in the computed form) */
        if (/^(box-shadow|text-shadow|font-stretch|font-width|corner-.*-shape)$/.test(prop) && value !== 'none') return true;
        if (/^(clip-path|shape-outside|offset-path)$/.test(prop) && /\bat\b|closest-|farthest-|shape\(/.test(value)) return true;
        if (/^(column|row)-rule-width$/.test(prop) && /thin|medium|thick/.test(value)) return true;
        if (prop === 'zoom' && !/^\s*[\d.]+\s*$/.test(value)) return true;
        if ((prop === 'filter' || prop === 'backdrop-filter') && /%|\(\s*\)|drop-shadow\(/.test(value)) return true;
        if (/^(min-|max-)?(width|height)$/.test(prop) && /calc-size\(|^\s*(auto|min-content|max-content|fit-content|stretch)\s*$/i.test(value)) return true;
        if (RELATIVE.test(value)) return true;
        /* (what depends on the element's place among its siblings) */
        if (/sibling-(index|count)\(|random\(/i.test(value)) return true;
        if (COLORISH.test(prop) && !/^\s*[-+\d.]/.test(value) && value !== 'none') return true;
        return false;
    }
    /* The computed value of prop with this declaration in force on el. */
    function readWith(el, prop, value) {
        /* (calc-size(): its length, worked out from its basis here) */
        if (value && /calc-size\(/i.test(value) && SIZE_PROP.test(prop)) {
            var sized = calcSizePx(el, /width/.test(prop) ? 'width' : 'height', value);
            setStyle(el, prop + ': ' + value);
            if (sized !== null) return sized;
        }
        setStyle(el, value === null ? null : prop + ': ' + value);
        /* (a size comes from the box: with this one) */
        if (prop === 'font-size') void el.offsetHeight;
        /* (no inset at all doesn't go between, whatever it's used as; a percentage
         * is a computed value, what it comes to isn't) */
        if (/^(left|right|top|bottom)$/.test(prop) && global.__cyberComputedValue(el, prop) === 'auto') return 'auto';
        if (/^(left|right|top|bottom)$/.test(prop)) {
            var rawPct = global.__cyberComputedValue(el, prop);
            if (rawPct && rawPct.indexOf('%') >= 0 && rawPct.indexOf('calc-size') < 0) return rawPct;
        }
        /* (what the declaration comes to, not what a running animation makes of it) */
        if (prop.lastIndexOf('--', 0) !== 0 && !/^(left|right|top|bottom)$/.test(prop) && global.__cyberComputedValue && global.__cyberAnimRunning && global.__cyberAnimRunning(el).length) {
            var unanimated = global.__cyberComputedValue(el, prop, false, true);
            if (typeof unanimated === 'string') return unanimated;
        }
        return global.getComputedStyle(el).getPropertyValue(prop);
    }

    /* ---- CSS animations and transitions of what the engine doesn't animate
     * itself: values for getComputedStyle, from the rules and the same
     * interpolation.  (Layout and paint don't see them.) ---- */
    var keyframesCache = new WeakMap();
    function keyframesOf(doc, name) {
        /* (each document's own; gone with the sheet it was in, or a change to it) */
        var byDoc = doc ? keyframesCache.get(doc) : null;
        if (doc && !byDoc) keyframesCache.set(doc, byDoc = new Map());
        var hit = byDoc ? byDoc.get(name) : null;
        if (hit) {
            var sh = hit.rule.parentStyleSheet;
            while (sh && sh.parentStyleSheet) sh = sh.parentStyleSheet;
            var live = sh && (Array.prototype.indexOf.call(doc.styleSheets, sh) >= 0 || (doc.adoptedStyleSheets || []).indexOf(sh) >= 0);
            if (live && hit.rule.cssRules.length === hit.n && hit.rule.name === name) return hit.frames;
            byDoc.delete(name);
        }
        var found = null;
        var walk = function (rules) {
            for (var i = 0; i < rules.length; i++) {
                var r = rules[i];
                if (r.keyRules || (r.cssRules && r.name === name && r.type === 7)) found = r.name === name ? r : found;
                else if (r.cssRules && !r.selectorText) walk(r.cssRules);
            }
        };
        for (var s = 0; s < doc.styleSheets.length; s++) {
            try { walk(doc.styleSheets[s].cssRules); } catch (e) { /* (cross-origin) */ }
        }
        if (!found) return null;
        var frames = [];
        for (var k = 0; k < found.cssRules.length; k++) {
            var fr = found.cssRules[k];
            String(fr.keyText).split(',').forEach(function (key) {
                key = key.trim().toLowerCase();
                frames.push({ at: key === 'from' ? 0 : key === 'to' ? 1 : parseFloat(key) / 100, style: fr.style });
            });
        }
        frames.sort(function (a, b) { return a.at - b.at; });
        if (byDoc) byDoc.set(name, { rule: found, n: found.cssRules.length, frames: frames });
        return frames;
    }
    function computedInContext(el, prop, value, base) {
        if (!needsResolving(prop, value)) return value;
        /* (a size's plain length: worked out, not read back with the animation on it) */
        if (SIZE_PROP.test(prop) && global.__cyberComputeLength && value.indexOf('%') < 0 && value.indexOf('var(') < 0 &&
            (/^\s*[-+\d.][\d.]*[a-z]+\s*$/i.test(value) || /^\s*(calc|min|max|clamp)\(/i.test(value))) {
            var len = global.__cyberComputeLength(el, value);
            if (typeof len === 'string' && len) return len;
        }
        var v = readWith(el, prop, value);
        setStyle(el, null);
        applyTarget(el);
        return v || value;
    }
    /* (a physical size's logical name, on this box) */
    function sizeLogical(el, prop) {
        var m = /^(min-|max-|)(width|height)$/.exec(prop);
        if (!m) return null;
        var vert = !/^horizontal/.test(global.getComputedStyle(el).writingMode || 'horizontal-tb');
        return m[1] + ((m[2] === 'width') !== vert ? 'inline-size' : 'block-size');
    }
    /* A CSS animation's keyframes as script sees them: frames of one offset, easing and
     * composite as one; what the ends leave out, as computed on the element. */
    function cssKeyframes(el, name) {
        if (!el) return [];
        var frames = keyframesOf(el.ownerDocument, name);
        if (!frames) return [];
        var cs = global.getComputedStyle(el), dflt = listItem(cs.animationTimingFunction || 'ease', 0);
        var out = [], all = Object.create(null), custom = {};
        var subst = function (v, f) {
            for (var n = 0; n < 8 && /var\(/.test(v); n++) {
                v = v.replace(/var\(\s*(--[^,)\s]+)\s*(?:,([^()]*))?\)/g, function (m, p, fb) {
                    var own = f.style.getPropertyValue(p);
                    return own || cs.getPropertyValue(p) || fb || '';
                });
            }
            return v.trim();
        };
        frames.forEach(function (f) {
            var easing = f.style.getPropertyValue('animation-timing-function');
            /* (var() in a keyframe's easing isn't taken) */
            easing = easing && !/var\(/.test(easing) ? easing : dflt;
            var composite = f.style.getPropertyValue('animation-composition') || 'auto';
            var slot = null;
            for (var i = 0; i < out.length; i++) if (out[i].offset === f.at && out[i].easing === easing && out[i].composite === composite) slot = out[i];
            for (var k = 0; k < f.style.length; k++) {
                var p = f.style.item(k);
                if (p.indexOf('--') === 0 || NOT_ANIMATABLE.test(p)) continue;
                if (!slot) { slot = { offset: f.at, easing: easing, composite: composite, props: {} }; out.push(slot); }
                slot.props[p] = subst(f.style.getPropertyValue(p), f);
                all[p] = true;
            }
        });
        if (!out.length) return [];
        [0, 1].forEach(function (end) {
            var missing = Object.keys(all).filter(function (p) {
                return !out.some(function (s) { return s.offset === end && p in s.props; });
            });
            if (!missing.length) return;
            var slot = null;
            for (var i = 0; i < out.length; i++) if (out[i].offset === end && out[i].easing === dflt) slot = out[i];
            if (!slot) { slot = { offset: end, easing: dflt, composite: 'replace', props: {} }; out.push(slot); }
            missing.forEach(function (p) { slot.props[p] = cs.getPropertyValue(p); });
        });
        var order = out.map(function (s, i) { return { s: s, i: i }; });
        order.sort(function (a, b) { return a.s.offset - b.s.offset || a.i - b.i; });
        return order.map(function (e) {
            var o = { offset: e.s.offset, computedOffset: e.s.offset, easing: e.s.easing, composite: e.s.composite };
            Object.keys(e.s.props).forEach(function (p) { o[idlName(p)] = e.s.props[p]; });
            return o;
        });
    }
    /* (a custom property under @keyframes, read by script) */
    /* (a registered custom property under a transition: what it was last, and what it is now) */
    var customLast = new WeakMap();
    Object.defineProperty(global, '__cyberCustomTransition', { configurable: true, value: function (el, prop, base) {
        var m = customLast.get(el);
        if (!m) customLast.set(el, m = Object.create(null));
        var before = prop in m ? m[prop] : base;
        m[prop] = base;
        var v = cssTransitionOver(el, prop, base, before, base, before);
        return typeof v === 'string' ? v : base;
    } });
    Object.defineProperty(global, '__cyberCustomCssAnim', { configurable: true, value: function (el, prop, base) {
        return cssAnimationsOver(el, prop, base, base);
    } });
    /* (a pseudo-element's @keyframes animations: over what its element works out) */
    Object.defineProperty(global, '__cyberPseudoCssAnim', { configurable: true, value: function (el, ps, prop, base) {
        return cssAnimationsOver(el, prop, base, base, ps);
    } });
    function cssAnimationsOver(el, prop, base, specBase, ps) {
        var running = global.__cyberAnimRunning(el, ps || 0), v = base;
        for (var i = 0; i + 1 < running.length; i += 2) {
            var frames = keyframesOf(el.ownerDocument, running[i]), p = running[i + 1];
            var comp = listItem(global.getComputedStyle(el).animationComposition || 'replace', i / 2);
            if (!frames) continue;
            var pts = [];
            var alias = sizeLogical(el, prop);
            for (var f = 0; f < frames.length; f++) {
                var val = frames[f].style.getPropertyValue(prop);
                /* (by a logical name: whatever it says) */
                if (!val && alias) {
                    var byLogical = frames[f].style.getPropertyValue(alias);
                    if (byLogical) val = byLogical;
                }
                if (val) pts.push({ at: frames[f].at, value: val, composite: frames[f].style.animationComposition || comp });
            }
            if (!pts.length) continue;
            if (pts[0].at !== 0) pts.unshift({ at: 0, value: null });
            if (pts[pts.length - 1].at !== 1) pts.push({ at: 1, value: null });
            var k = 1;
            while (k < pts.length - 1 && p >= pts[k].at) k++;
            var a = pts[k - 1], b = pts[k], span = b.at - a.at, local = span > 0 ? (p - a.at) / span : 1;
            var under = v;
            /* (a keyword without allow-keywords: it doesn't interpolate) */
            if (SIZE_PROP.test(prop)) {
                /* (as composited onto what's declared under it: a keyword added to is a calc-size() of it) */
                var specOf = function (pt) {
                    if (pt.value === null) return specBase;
                    return (pt.composite === 'add' || pt.composite === 'accumulate') && typeof specBase === 'string' ? addValues(prop, specBase, pt.value, pt.composite) : pt.value;
                };
                if (!sizesInterpolate(el, prop, specOf(a), specOf(b))) { a = local < 0.5 ? a : b; b = a; local = 0; }
            }
            var at = function (pt) {
                if (pt.value === null) return under;
                var comp = pt.composite === 'add' || pt.composite === 'accumulate';
                /* (a size keyword under it: added onto the keyword, not the length the box came to) */
                var base_ = comp && SIZE_PROP.test(prop) && typeof specBase === 'string' && SIZE_KEYWORD.test(specBase) ? specBase.trim() : under;
                var u = computedInContext(el, prop, pt.value, base_);
                return comp ? addValues(prop, base_, u, pt.composite) : u;
            };
            var atA = at(a), atB = at(b);
            /* (a keyword, between sizes: what it comes to) */
            var spi = atA !== atB ? sizePctIndefinite(el, prop, atA, atB, a.value === null ? specBase : a.value, b.value === null ? specBase : b.value) : null;
            if (spi) { atA = spi[0]; atB = spi[1]; }
            else if (atA !== atB) { atA = sizeResolved(el, prop, atA); atB = sizeResolved(el, prop, atB); }
            v = interpolate(prop, atA, atB, local);
            /* (a calc-size() composited: the length it comes to here) */
            if (SIZE_PROP.test(prop) && typeof v === 'string' && /^\s*calc-size\(/i.test(v)) v = sizeResolved(el, prop, v);
        }
        return v;
    }
    /* calc-size(basis, expression), on a box: its length. */
    function firstComma(s) {
        for (var i = 0, d = 0; i < s.length; i++) {
            if (s[i] === '(') d++;
            else if (s[i] === ')') d--;
            else if (s[i] === ',' && !d) return i;
        }
        return -1;
    }
    function calcSizePx(el, axis, v) {
        var m = /^\s*calc-size\(([\s\S]*)\)\s*$/i.exec(v);
        /* (a plain length needs no layout) */
        var plain = function (t) {
            if (t.indexOf('%') >= 0 || SIZE_KEYWORD.test(t)) return readWith(el, axis, t);
            var got = global.__cyberComputeLength(el, t);
            return got === null ? readWith(el, axis, t) : got;
        };
        if (!m) return plain(v);
        var c = firstComma(m[1]);
        if (c < 0) return null;
        var basis = m[1].slice(0, c).trim(), expr = m[1].slice(c + 1).trim();
        var px = basis.toLowerCase() === 'any' ? '0px' : calcSizePx(el, axis, basis);
        if (px === null) return null;
        return plain('calc(' + expr.replace(/\bsize\b/g, px) + ')');
    }
    var calcMemo = new WeakMap(), calcMemoAt = -1;
    Object.defineProperty(global, '__cyberCalcSize', { configurable: true, value: function (el, prop, spec) {
        var axis = /width/.test(prop) ? 'width' : 'height';
        /* (reading it lays out; a task's pages of them need only once each) */
        var now = global.__cyberAnimNow();
        if (now !== calcMemoAt) { calcMemo = new WeakMap(); calcMemoAt = now; }
        var memo = calcMemo.get(el);
        if (!memo) calcMemo.set(el, memo = {});
        var key = axis + '|' + spec + '|' + (el.getAttribute('style') || '');
        /* (only for a box that is animating: others can change other ways) */
        var moving = global.__cyberAnimRunning(el).length > 0 || parseFloat(global.getComputedStyle(el).transitionDuration) > 0;
        if (moving && key in memo) return memo[key];
        var v = calcSizePx(el, axis, spec);
        /* (a size is never under nothing) */
        if (typeof v === 'string' && /^\s*-[\d.]/.test(v)) v = '0px';
        /* (while the effects are being sampled, what was being read stays) */
        if (!applying) {
            setStyle(el, null);
            applyTarget(el);
        } else setStyle(el, prop + ': ' + spec);
        memo[key] = v;
        return v;
    } });
    /* What a size's calc-size() builds on: a keyword, 'pct', or 'any'. */
    function sizeBasis(v) {
        v = v.trim();
        var m = /^calc-size\(([\s\S]*)\)$/i.exec(v);
        if (m) {
            var c = firstComma(m[1]);
            if (c < 0) return 'any';
            var b = m[1].slice(0, c).trim();
            if (/^calc-size\(/i.test(b)) return sizeBasis(b);
            if (/^any$/i.test(b)) return 'any';
            if (SIZE_KEYWORD.test(b)) return b.toLowerCase();
            return b.indexOf('%') >= 0 ? 'pct' : 'any';
        }
        return SIZE_KEYWORD.test(v) ? v.toLowerCase() : 'any';
    }
    /* (how many copies of its innermost basis a calc-size() comes to: each level's
     * uses of size times its basis's) */
    function sizeExpansion(v) {
        var m = /^\s*calc-size\(([\s\S]*)\)\s*$/i.exec(String(v));
        if (!m) return 1;
        var c = firstComma(m[1]);
        if (c < 0) return 1;
        var uses = (m[1].slice(c + 1).match(/\bsize\b/g) || []).length;
        return Math.max(uses, 1) * sizeExpansion(m[1].slice(0, c));
    }
    /* Whether two declared sizes interpolate (css-values-5 calc-size, css-sizing-4
     * interpolate-size); null: what the property starts as. */
    function sizesInterpolate(el, prop, a, b) {
        var dflt = /^max-/.test(prop) ? 'none' : 'auto';
        var named = function (x) { return x === null || x === undefined || /^\s*(initial|unset|revert|revert-layer)\s*$/i.test(x) ? dflt : x; };
        a = named(a);
        b = named(b);
        if (a === 'none' || b === 'none') return false;
        var calc = /calc-size\(/i.test(a) || /calc-size\(/i.test(b);
        var ka = SIZE_KEYWORD.test(a), kb = SIZE_KEYWORD.test(b);
        if (!calc && (ka || kb)) {
            if (ka && kb) return false;
            if (global.getComputedStyle(el).interpolateSize !== 'allow-keywords') return false;
        }
        /* (not where going between would expand too far: csswg-drafts 10369) */
        if (sizeExpansion(a) > 10000 || sizeExpansion(b) > 10000) return false;
        var ba = sizeBasis(a), bb = sizeBasis(b);
        return ba === bb || ba === 'any' || bb === 'any';
    }
    var SIZE_PROP = /^(min-|max-)?(width|height|inline-size|block-size)$/, SIZE_KEYWORD = /^\s*(auto|min-content|max-content|fit-content|stretch|none)\s*$/i;
    var transitionsOf = new WeakMap();
    function listItem(text, i) {
        var parts = String(text).split(/,(?![^(]*\))/).map(function (x) { return x.trim(); });
        return parts[i % parts.length];
    }
    function seconds(t) {
        var v = parseFloat(t);
        return /ms\s*$/.test(t) ? v : v * 1000;
    }
    /* A size's keyword as a length, what the box would have by it (a minimum's
     * or maximum's too: as width or height have it).  'none' has none. */
    /* (a calc-size() of a keyword and a percentage of a height that isn't definite:
     * the percentage, in the calc-size() they go between, comes to 0) */
    function sizePctIndefinite(el, prop, a, b, ra, rb) {
        /* (as declared, when that's known: what they are computed to has lost the calc-size()) */
        if (typeof ra === 'string' && typeof rb === 'string') { a = ra; b = rb; }
        if (!/height|block-size/.test(prop) || typeof a !== 'string' || typeof b !== 'string') return null;
        var kw = /^\s*calc-size\(\s*(auto|min-content|max-content|fit-content)\s*,/i;
        var plain = function (x) { return x.indexOf('%') >= 0 && !/calc-size\(/i.test(x) && !SIZE_KEYWORD.test(x); };
        /* (two calc-size()s of lengths, one a percentage: the basis they go between has one, so it's auto) */
        var lb = /^\s*calc-size\(\s*([^,]*?)\s*,/i, ma = lb.exec(a), mb = lb.exec(b);
        var lens = ma && mb && !SIZE_KEYWORD.test(ma[1]) && !SIZE_KEYWORD.test(mb[1]) && !/calc-size|any/i.test(ma[1] + mb[1]) &&
                   (ma[1] + mb[1]).indexOf('%') >= 0 && ma[1].toLowerCase() !== mb[1].toLowerCase();
        if (!lens && !((kw.test(a) && plain(b)) || (kw.test(b) && plain(a)))) return null;
        var probe = readWith(el, 'height', 'calc(100% + 54321px)');
        setStyle(el, null);
        if (!applying) applyTarget(el);
        if (!probe || parseFloat(probe) >= 54321) return null;
        if (lens) {
            var auto = function (x, m) { return 'calc-size(auto' + x.slice(m[0].length - 1); };
            return [sizeResolved(el, prop, auto(a, ma)), sizeResolved(el, prop, auto(b, mb))];
        }
        var zero = function (x) { return plain(x) ? x.replace(/[-+]?(?:\d+\.?\d*|\.\d+)(?:e[-+]?\d+)?%/gi, '0px') : x; };
        return [sizeResolved(el, prop, zero(a)), sizeResolved(el, prop, zero(b))];
    }
    function sizeResolved(el, prop, v) {
        if (!SIZE_PROP.test(prop) || typeof v !== 'string' || /^\s*none\s*$/i.test(v)) return v;
        /* (a length as it is: none of its style asked for, which brings the page's style up to date) */
        var cs0 = /^\s*calc-size\(/i.test(v);
        if (!cs0 && !SIZE_KEYWORD.test(v)) return v;
        /* (a logical size: the physical one it is in this writing mode) */
        var horiz = /^horizontal/.test(global.getComputedStyle(el).writingMode || 'horizontal-tb');
        var wide = /width/.test(prop) || (/inline-size/.test(prop) && horiz) || (/block-size/.test(prop) && !horiz);
        /* (a calc-size() that adding made: its length on this box) */
        if (/^\s*calc-size\(/i.test(v)) {
            var cz = calcSizePx(el, wide ? 'width' : 'height', v);
            setStyle(el, null);
            if (!applying) applyTarget(el);
            return cz === null ? v : /^\s*-[\d.]/.test(cz) ? '0px' : cz;
        }
        if (!SIZE_KEYWORD.test(v)) return v;
        /* (a minimum's or maximum's keyword: the size it names, not held by the limits in force now) */
        var lift = /^(min|max)-/.test(prop) ? (wide ? '; min-width: 0px; max-width: none' : '; min-height: 0px; max-height: none') : '';
        var got = readWith(el, wide ? 'width' : 'height', v + lift);
        setStyle(el, null);
        if (!applying) applyTarget(el);
        return got || v;
    }
    /* (the last that covers it: by its name, by a shorthand's, or all) */
    var longhandsMemo = new Map();
    var LEGACY_ALIAS = { 'font-stretch': 'font-width', 'font-width': 'font-stretch' };
    function transitionItem(names, prop, alias) {
        for (var i = names.length - 1; i >= 0; i--) {
            var nm = names[i];
            if (nm === prop || nm === alias || LEGACY_ALIAS[prop] === nm) return i;
            if (nm === 'none' || nm === 'all') continue;
            var ls = longhandsMemo.get(nm);
            if (ls === undefined) longhandsMemo.set(nm, ls = global.__cyberCssLonghands(nm));
            if (ls && ls.indexOf(prop) >= 0) return i;
        }
        return names.lastIndexOf('all');
    }
    /* (an element's transition-property list while the document is unchanged: each property read of a
     * transitioning element asks, and a style look-up per ask was most of a page's script time) */
    var tpNames = new WeakMap();
    function cssTransitionOver(el, prop, base, before, specNow, specBefore) {
        var cs_ = null, csL = function () { return cs_ || (cs_ = global.getComputedStyle(el)); };
        var st_ = typeof global.__cyberDomStamp === 'function' ? global.__cyberDomStamp() : NaN, tp_ = tpNames.get(el), names;
        if (tp_ && tp_.s === st_) names = tp_.n;
        else {
            names = String(csL().transitionProperty).split(',').map(function (x) { return x.trim(); });
            if (st_ === st_) tpNames.set(el, { s: st_, n: names });
        }
        var at = transitionItem(names, prop, sizeLogical(el, prop));
        var state = transitionsOf.get(el);
        if (!state) transitionsOf.set(el, state = new Map());
        var rec = state.get(prop);
        var fresh = !rec;
        if (!rec) { state.set(prop, rec = { last: before === undefined ? base : before, lastSpec: specBefore, run: null }); }
        var now = global.__cyberAnimNow();
        var fromSpec = rec.lastSpec;
        /* (the same length but for its rounding: no change) */
        var pxa_ = /^\s*(-?[\d.]+(?:e[-+]?\d+)?)px\s*$/i.exec(String(base)), pxb_ = /^\s*(-?[\d.]+(?:e[-+]?\d+)?)px\s*$/i.exec(String(rec.last));
        if (pxa_ && pxb_ && base !== rec.last && Math.abs(+pxa_[1] - +pxb_[1]) < 1e-4) base = rec.last;
        if (base === rec.last) rec.lastSpec = specNow;
        /* (what comes down from a parent that is transitioning it doesn't start one) */
        var pe = el.parentElement, up = null, prec = null;
        /* (a parent with transitions of its own, only: reading one lays out and runs its transitions) */
        if (pe && global.__cyberHasAnimSpec(pe) && (base !== rec.last || fresh || transitionsOf.get(pe))) {
            var heldEl = tfEl, pcs = global.getComputedStyle(pe);
            if ((base !== rec.last || fresh) && pcs.transitionDuration !== '0s') pcs.getPropertyValue(prop);
            var pst = transitionsOf.get(pe);
            prec = pst && pst.get(prop);
            /* (it may have got what the parent's at, or where it's going) */
            if (prec && prec.run && !transitionDone(prec.run, now) &&
                (prec.run.to === base || transitionValue(prop, prec.run, now) === base || pcs.getPropertyValue(prop) === base)) up = prec.run;
            tfEl = heldEl;
        }
        if (base !== rec.last) {
            var from = rec.last;
            /* (one running: from where it has got to) */
            if (rec.run) {
                from = transitionValue(prop, rec.run, now);
                transitionCancel(el, prop, rec.run, now);
            }
            rec.last = base;
            rec.lastSpec = specNow;
            rec.run = null;
            /* (inherited from a parent that transitions it too: the parent's transition, none here) */
            var upDecl_ = false;
            if (at >= 0 && !up && (specNow === null || specNow === undefined || /^\s*inherit\s*$/i.test(String(specNow))) && pe && global.__cyberHasAnimSpec(pe)) {
                var pcs_ = global.getComputedStyle(pe), pn_ = String(pcs_.transitionProperty).split(',').map(function (x) { return x.trim(); });
                var pi_ = transitionItem(pn_, prop, sizeLogical(pe, prop));
                upDecl_ = pi_ >= 0 && seconds(listItem(pcs_.transitionDuration, pi_)) + Math.max(0, seconds(listItem(pcs_.transitionDelay, pi_))) > 0;
            }
            if (at >= 0 && !up) {
                var dur = seconds(listItem(csL().transitionDuration, at)), delay = seconds(listItem(csL().transitionDelay, at));
                var discrete = listItem(csL().transitionBehavior || 'normal', at) === 'allow-discrete';
                var id = function (x) { return x; };
                var can = /^(transform|filter|backdrop-filter|translate|rotate|scale|transform-origin|font-palette)$/.test(prop) ||
                          (SHAPE_PROP.test(prop) && (pathInterpolate(from, base, 0) !== null || shapeInterpolate(from, base, 0) !== null || insetInterpolate(from, base, 0, prop) !== null)) ||
                          (RULE_LIST.test(prop) && /,|repeat\(/i.test(from + base) && ruleInterpolate(prop, from, base, 0) !== null) ||
                          (REPEATABLE.test(prop) ? repeatableInterpolate(prop, from, base, id) !== null :
                           prop === 'box-shadow' || prop === 'text-shadow' ? shadowInterpolate(prop, from, base, id) !== null :
                           prop === 'font-variation-settings' ? (function () {
                               /* (the same axes, in any order) */
                               var tags = function (v) { var o = [], m, re = /["']([^"']{4})["']\s+-?[\d.]/g; while ((m = re.exec(String(v)))) o.push(m[1]); return o.sort().join(); };
                               var ta = tags(from);
                               return !!ta && ta === tags(base);
                           })() :
                           prop === 'aspect-ratio' ? (function () { var p0 = ratioParts(from), p1 = ratioParts(base); return !!(p0 && p1 && p0.auto === p1.auto && p0.w && p0.h && p1.w && p1.h); })() :
                           combine(prop, from, base, id) !== null);
                if (SIZE_PROP.test(prop)) can = sizesInterpolate(el, prop, fromSpec, specNow);
                /* (what only steps: no transition but by allow-discrete) */
                if (DISCRETE.test(prop)) can = false;
                if (TRACK_PROP.test(prop)) can = trackInterpolate(from, base, 0) !== null;
                if (wideColorPairs(from, base)) can = true;
                if (/^corner-.*-shape$/.test(prop)) can = true;
                if (prop === 'offset-rotate') { var rf = offsetRotateParts(from), rt = offsetRotateParts(base); can = !!(rf && rt && rf.flag === rt.flag); }
                if (IMAGE_PROP.test(prop)) can = true;
                if (prop === 'border-shape') can = borderShapeInterpolate(from, base, 0) !== null;
                if (prop === 'font-style' || prop === 'dynamic-range-limit') can = true;
                if (prop === 'visibility') can = true;
                /* (auto is used as nothing, each side by itself) */
                if (prop === 'text-decoration-inset') can = true;
                /* (the baseline goes between lengths as none at all) */
                if (prop === 'vertical-align' && (from === 'baseline' || base === 'baseline') && /[\d)]/.test(from === 'baseline' ? base : from)) can = true;
                if (/^border-(top|bottom)-(left|right)-radius$/.test(prop) || /^border-(start|end)-(start|end)-radius$/.test(prop)) can = true;
                if (/(^|-)color$/.test(prop) && rgbaOf(from) && rgbaOf(base)) can = true;
                if (prop === 'filter' || prop === 'backdrop-filter') can = filterInterpolate(prop, from, base, id) !== null;
                if (dur + delay > 0 && (can || discrete)) {
                    var easing;
                    try { easing = parseEasing(listItem(csL().transitionTimingFunction, at)); } catch (e) { easing = LINEAR; }
                    var spt = can ? sizePctIndefinite(el, prop, from, base, fromSpec, specNow) : null;
                    rec.run = { from: spt ? spt[0] : can ? sizeResolved(el, prop, from) : from, to: spt ? spt[1] : can ? sizeResolved(el, prop, base) : base, start: now, dur: dur, delay: delay, easing: easing, flip: !can };
                    /* (one the engine runs too has its events and its animation there) */
                    /* (inherited, of a parent's percentage: the engine has no length to go between, so script's) */
                    var inhPct_ = function (sp) {
                        if (sp && !/^\s*inherit\s*$/i.test(sp)) return false;
                        var pe_ = el.parentElement, pv_ = pe_ && global.__cyberComputedValue ? global.__cyberComputedValue(pe_, prop) : null;
                        return typeof pv_ === 'string' && pv_.indexOf('%') >= 0;
                    };
                    /* (the parent transitions it as well: its events are the parent's, none here) */
                    if (upDecl_) rec.run.quiet = true;
                    else if (ENGINE_RUNS.test(prop) && !/%/.test(String(specNow) + String(fromSpec)) && !inhPct_(specNow) && !inhPct_(fromSpec) && !wideColorPairs(from, base) && !(SIZE_PROP.test(prop) && /calc-size\(|^\s*(auto|none|min-content|max-content|fit-content|stretch)\s*$/i.test(String(specNow) + ' ' === ' ' ? '' : String(specNow)))) rec.run.quiet = true;
                    else transitionEvents(el, prop, rec.run);
                }
            }
        }
        if (up && !rec.run) return prec.run.to === base ? transitionValue(prop, up, now) : base;
        return rec.run ? transitionValue(prop, rec.run, now) : base;
    }
    /* (these don't animate at all) */
    var NOT_ANIMATABLE = /^(interpolate-size|transition(-[a-z-]+)?|animation(-[a-z-]+)?)$/;
    var ENGINE_RUNS = /^(left|top|right|bottom|opacity|transform|width|height|color|background-color|(padding|margin)-(top|right|bottom|left)|border-(top|right|bottom|left)-width|font-size|letter-spacing|word-spacing|font-weight)$/;
    /* (filling forwards, as script can ask: in effect still) */
    function transitionDone(run, now) { return run.fill !== 'forwards' && run.fill !== 'both' && now - run.start - run.delay >= run.dur; }
    function transitionFire(el, type, prop, secs) {
        if (el.isConnected) el.dispatchEvent(new global.TransitionEvent(type, { bubbles: true, propertyName: prop, elapsedTime: secs, pseudoElement: '' }));
    }
    function transitionCancel(el, prop, run, now) {
        if (run.over || run.quiet) return;
        run.over = true;
        if (run.endTimer) global.clearTimeout(run.endTimer);
        var t = Math.max(0, now - run.start - Math.max(run.delay, 0)) / 1000;
        global.setTimeout(function () { transitionFire(el, 'transitioncancel', prop, t); }, 0);
    }
    /* (the engine's events for one of those it runs itself; these from timers) */
    function transitionEvents(el, prop, run) {
        var d = run.delay, wait = Math.max(d, 0), late = Math.max(-d, 0) / 1000;
        global.setTimeout(function () {
            if (run.over) return;
            transitionFire(el, 'transitionrun', prop, late);
            if (wait === 0) transitionFire(el, 'transitionstart', prop, late);
        }, 0);
        if (wait > 0) global.setTimeout(function () { if (!run.over) transitionFire(el, 'transitionstart', prop, late); }, wait);
        transitionArm(el, prop, run, global.__cyberAnimNow());
    }
    function transitionArm(el, prop, run, now) {
        if (run.endTimer) global.clearTimeout(run.endTimer);
        run.endTimer = global.setTimeout(function () {
            if (run.over) return;
            run.over = true;
            transitionFire(el, 'transitionend', prop, run.dur / 1000);
            if (run.done) run.done();
        }, Math.max(run.start + run.delay + run.dur - now, 0));
    }
    /* What getAnimations() has for one of them. */
    function transitionAnimation(el, prop, run) {
        if (run.anim) return run.anim;
        var a = Object.create(CSSTransition.prototype);
        var own = function (name, get, set) { Object.defineProperty(a, name, { configurable: true, enumerable: true, get: get, set: set }); };
        var total = function () { return run.delay + run.dur; };
        var val = function (name, v) { Object.defineProperty(a, name, { configurable: true, enumerable: true, writable: true, value: v }); };
        val('id', '');
        hide(a, '_tp', prop);
        val('onfinish', null);
        val('oncancel', null);
        val('onremove', null);
        val('finished', new Promise(function (ok) { run.done = function () { ok(a); }; }));
        own('currentTime', function () { return run.over ? total() : global.__cyberAnimNow() - run.start; }, function (t) {
            var now = global.__cyberAnimNow();
            run.start = now - Number(t);
            if (!run.over) transitionArm(el, prop, run, now);
            /* (style read after this: as it is at that time, the element marked changed) */
            if (!applying) { setStyle(el, '--cyber-seek: 1'); setStyle(el, null); applyTarget(el); }
        });
        own('startTime', function () { return run.start; }, function (t) {
            run.start = Number(t);
            if (!run.over) transitionArm(el, prop, run, global.__cyberAnimNow());
        });
        own('playState', function () { return run.over ? 'finished' : 'running'; });
        own('pending', function () { return false; });
        own('playbackRate', function () { return 1; }, function () {});
        own('timeline', function () { return defaultTimeline; });
        own('replaceState', function () { return 'active'; });
        var timing = function () { return { delay: run.delay, endDelay: 0, fill: run.fill || 'backwards', iterationStart: 0, iterations: 1, duration: run.dur, direction: 'normal', easing: 'ease' }; };
        val('effect', { target: el, pseudoElement: null, getTiming: timing, getKeyframes: function () {
                            var f0 = { offset: 0, computedOffset: 0, easing: 'linear', composite: 'auto' }, f1 = { offset: 1, computedOffset: 1, easing: 'linear', composite: 'auto' };
                            f0[prop.lastIndexOf('--', 0) === 0 ? prop : idlName(prop)] = String(run.from); f1[prop.lastIndexOf('--', 0) === 0 ? prop : idlName(prop)] = String(run.to);
                            return [f0, f1];
                        },
                        getComputedTiming: function () {
                            var t = timing(), c = a.currentTime;
                            t.endTime = total(); t.activeDuration = run.dur; t.localTime = c;
                            t.progress = run.dur > 0 ? Math.max(0, Math.min(1, (c - run.delay) / run.dur)) : 1;
                            t.currentIteration = 0;
                            return t;
                        },
                        updateTiming: function (o) { if (o && o.fill !== undefined) run.fill = String(o.fill); } });
        val('cancel', function () { if (!run.over) transitionCancel(el, prop, run, global.__cyberAnimNow()); });
        val('finish', function () { a.currentTime = total(); });
        ['pause', 'play', 'reverse', 'persist', 'commitStyles', 'updatePlaybackRate', 'addEventListener', 'removeEventListener'].forEach(function (n) { val(n, function () {}); });
        run.anim = a;
        return a;
    }
    function transitionValue(prop, run, now) {
        var x = run.dur > 0 ? (now - run.start - run.delay) / run.dur : 1;
        /* (colors in oklab are in it at their ends too) */
        if (x <= 0) return wideColorPairs(run.from, run.to) ? interpolate(prop, run.from, run.to, 0) : run.from;
        if (x >= 1) return wideColorPairs(run.from, run.to) && (run.fill === 'forwards' || run.fill === 'both') ? interpolate(prop, run.from, run.to, 1) : run.to;
        if (run.flip) return run.easing.fn(x) < 0.5 ? run.from : run.to;
        return interpolate(prop, run.from, run.to, run.easing.fn(x));
    }
    Object.defineProperty(global, '__cyberGenericAnim', { configurable: true, value: function (el, prop, base, before, keyframesOnly, specNow, specBefore) {
        /* (a view transition's snapshot reading every property: a running transition's value as it stands, none started) */
        if (global.__cyberVtSnapping) {
            var vst = transitionsOf.get(el), vrec = vst && vst.get(prop);
            if (!vrec || !vrec.run || transitionDone(vrec.run, global.__cyberAnimNow())) return base;
        }
        tfEl = el;
        /* (a transition script started, of what the engine can't go between: its value) */
        if (keyframesOnly) {
            var tst = transitionsOf.get(el), trec = tst && tst.get(prop), tnow = global.__cyberAnimNow();
            if (trec && trec.run && !transitionDone(trec.run, tnow) && (trec.run.flip || !trec.run.quiet)) {
                var tv = transitionValue(prop, trec.run, tnow);
                if (typeof tv === 'string') return cssAnimationsOver(el, prop, tv, specNow);
            }
        }
        if (keyframesOnly) {
            /* (only keyframes with calc-size(): the rest the engine has dealt with) */
            var names = global.__cyberAnimRunning(el), some = (global.getComputedStyle(el).animationComposition || 'replace') !== 'replace';
            for (var ni = 0; ni + 1 < names.length && !some; ni += 2) {
                var fs = keyframesOf(el.ownerDocument, names[ni]);
                for (var fi = 0; fs && fi < fs.length && !some; fi++) some = (/color/.test(prop) && /\b(?:color|lab|lch|oklab|oklch|color-mix)\(/.test(fs[fi].style.getPropertyValue(prop))) || !!fs[fi].style.animationComposition || /calc-size\(|^\s*(initial|unset)\s*$/.test(fs[fi].style.getPropertyValue(prop) || '') || SIZE_KEYWORD.test(fs[fi].style.getPropertyValue(prop) || '');
            }
            if (!some) return undefined;
        }
        if (NOT_ANIMATABLE.test(prop)) return base;
        var v = keyframesOnly ? base : cssTransitionOver(el, prop, base, before, specNow, specBefore);
        v = cssAnimationsOver(el, prop, v, specNow);
        if ((prop === 'clip-path' || prop === 'offset-path') && typeof v === 'string') v = v.replace(/\)\s+border-box\s*$/, ')');
        /* (a border of no style has no width, however it's animated) */
        if (/^border-(top|right|bottom|left)-width$/.test(prop) && typeof v === 'string' && v !== '0px' &&
            /^(none|hidden)$/.test(global.getComputedStyle(el).getPropertyValue(prop.replace('width', 'style')))) v = '0px';
        /* (a size part percentage: the length it comes to on this box) */
        if (SIZE_PROP.test(prop) && typeof v === 'string' && v !== base && v.indexOf('%') >= 0 && /^(width|height)$/.test(prop)) {
            var got = readWith(el, prop, v);
            setStyle(el, null);
            if (!applying) applyTarget(el);
            if (got) v = got;
        }
        return v;
    } });

    /* ---- timing (Web Animations 4.5-4.8) ---- */
    function timingOf(input) {
        var t = { delay: 0, endDelay: 0, fill: 'auto', iterationStart: 0, iterations: 1, duration: 'auto', direction: 'normal', easing: 'linear', fn: LINEAR.fn };
        return updateTiming(t, input);
    }
    function finiteNumber(v, what) {
        v = Number(v);
        if (!isFinite(v)) throw new TypeError(what + ' must be finite');
        return v;
    }
    function updateTiming(t, input) {
        if (input === undefined || input === null) return t;
        if (typeof input === 'number') input = { duration: input };
        if (typeof input !== 'object' && typeof input !== 'function') throw new TypeError('Invalid timing');
        var r = Object.assign({}, t);
        if (input.delay !== undefined) r.delay = finiteNumber(input.delay, 'delay');
        if (input.endDelay !== undefined) r.endDelay = finiteNumber(input.endDelay, 'endDelay');
        if (input.fill !== undefined) {
            r.fill = String(input.fill);
            if (['none', 'forwards', 'backwards', 'both', 'auto'].indexOf(r.fill) < 0) throw new TypeError('Invalid fill');
        }
        if (input.iterationStart !== undefined) {
            r.iterationStart = finiteNumber(input.iterationStart, 'iterationStart');
            if (r.iterationStart < 0) throw new TypeError('iterationStart must be non-negative');
        }
        if (input.iterations !== undefined) {
            r.iterations = Number(input.iterations);
            if (isNaN(r.iterations) || r.iterations < 0) throw new TypeError('iterations must be non-negative');
        }
        if (input.duration !== undefined) {
            if (input.duration === 'auto') r.duration = 'auto';
            else if (typeof input.duration === 'string') throw new TypeError('Invalid duration');
            else {
                r.duration = Number(input.duration);
                if (isNaN(r.duration) || r.duration < 0) throw new TypeError('duration must be non-negative');
            }
        }
        if (input.direction !== undefined) {
            r.direction = String(input.direction);
            if (['normal', 'reverse', 'alternate', 'alternate-reverse'].indexOf(r.direction) < 0) throw new TypeError('Invalid direction');
        }
        if (input.easing !== undefined) {
            var e = parseEasing(input.easing);
            r.easing = e.text;
            r.fn = e.fn;
        }
        return r;
    }
    /* (a progress-based timeline's: the timing's times as percentages of it, the end time 100%; Web Animations 2
     * "intrinsic iteration duration" and the conversion of specified times) */
    function progressOf(anim) { return !!(anim && anim._timeline && anim._timeline._progress); }
    function effTiming(effect) {
        var t = effect._t, anim = effect._anim;
        if (!progressOf(anim)) return t;
        var r = Object.assign({}, t);
        if (t.duration === 'auto') {
            r.delay = 0; r.endDelay = 0;
            r.duration = t.iterations > 0 && isFinite(t.iterations) ? 100 / t.iterations : 0;
            return r;
        }
        if (!isFinite(t.duration)) {
            r.delay = 0; r.endDelay = 0;
            r.duration = t.iterations > 0 && isFinite(t.iterations) ? 100 / t.iterations : 0;
            return r;
        }
        var total = t.delay + (t.iterations === 0 || t.duration === 0 ? 0 : t.duration * t.iterations) + t.endDelay;
        if (!(total > 0) || !isFinite(total)) { r.delay = 0; r.endDelay = 0; r.duration = 0; return r; }
        var k = 100 / total;
        r.delay = t.delay * k; r.endDelay = t.endDelay * k; r.duration = t.duration * k;
        return r;
    }
    function computedTiming(effect) {
        var anim = effect._anim, pg = !!(anim && anim._timeline && anim._timeline._progress);
        var t = pg ? effTiming(effect) : effect._t;
        var dur = t.duration === 'auto' ? 0 : t.duration;
        var active = t.iterations === 0 || dur === 0 ? 0 : dur * t.iterations;
        var end = Math.max(t.delay + active + t.endDelay, 0);
        var local = anim ? (pg ? currentOf(anim) : anim.currentTime) : null;
        var rate = anim ? anim._rate : 1;
        var c = { delay: t.delay, endDelay: t.endDelay, fill: t.fill, iterationStart: t.iterationStart, iterations: t.iterations,
                  duration: t.duration === 'auto' ? 0 : t.duration, direction: t.direction, easing: t.easing,
                  activeDuration: active, endTime: end, localTime: local === undefined ? null : local,
                  progress: null, currentIteration: null };
        if (local === null || local === undefined) { c.phase = 'idle'; return c; }
        var beforeEnd = Math.max(Math.min(t.delay, end), 0), activeEnd = Math.max(Math.min(t.delay + active, end), 0);
        var phase = local < beforeEnd || (rate < 0 && local === beforeEnd) ? 'before'
                  : local > activeEnd || (rate >= 0 && local === activeEnd) ? 'after' : 'active';
        c.phase = phase;
        var fill = t.fill === 'auto' ? 'none' : t.fill, activeTime = null;
        if (phase === 'active') activeTime = local - t.delay;
        else if (phase === 'before' && (fill === 'backwards' || fill === 'both')) activeTime = Math.max(local - t.delay, 0);
        else if (phase === 'after' && (fill === 'forwards' || fill === 'both')) activeTime = Math.max(Math.min(local - t.delay, active), 0);
        if (activeTime === null) return c;
        var overall = dur === 0 ? (phase === 'before' ? 0 : t.iterations) : activeTime / dur;
        overall += t.iterationStart;
        var simple = !isFinite(overall) ? t.iterationStart % 1 : overall % 1;
        if (simple === 0 && (phase === 'active' || phase === 'after') && (activeTime === active) && t.iterations !== 0 && overall !== 0) simple = 1;
        var iter = phase === 'after' && !isFinite(t.iterations) ? Infinity
                 : simple === 1 ? Math.floor(overall) - 1 : Math.floor(overall);
        var dir = t.direction, forwards = dir === 'normal' || (dir === 'alternate' && iter % 2 === 0) || (dir === 'alternate-reverse' && iter % 2 !== 0);
        if (dir === 'alternate' && iter === Infinity) forwards = true;
        var directed = forwards ? simple : 1 - simple;
        /* (the step easings' before flag: before the effect going forwards, or after it going backwards, Web Animations
         * "calculating the transformed progress") */
        var before = (phase === 'before' && forwards) || (phase === 'after' && !forwards);
        c.currentIteration = iter;
        c.progress = t.fn(directed, before);
        return c;
    }

    /* ---- keyframes ---- */
    function cssName(name) {
        if (name === 'cssFloat') return 'float';
        if (name === 'cssOffset') return 'offset';
        if (name.indexOf('--') === 0) return name;
        return name.replace(/[A-Z]/g, function (c) { return '-' + c.toLowerCase(); });
    }
    function idlName(name) {
        if (name === 'float') return 'cssFloat';
        if (name === 'offset') return 'cssOffset';
        if (name.indexOf('--') === 0) return name;
        return name.replace(/-([a-z])/g, function (all, c) { return c.toUpperCase(); });
    }
    var RESERVED = { offset: 1, easing: 1, composite: 1 };
    /* (a keyframe's member that is a CSS property: its IDL attribute name, cssFloat / cssOffset, or a custom property) */
    /* (properties whose animation type is "not animatable": never read from a keyframe, Web Animations 5.3.2) */
    var KF_NOT_ANIMATABLE = { animation: 1, animationComposition: 1, animationDelay: 1, animationDirection: 1, animationDuration: 1, animationFillMode: 1,
        animationIterationCount: 1, animationName: 1, animationPlayState: 1, animationTimingFunction: 1, animationTimeline: 1, animationRange: 1,
        animationRangeStart: 1, animationRangeEnd: 1, transition: 1, transitionBehavior: 1, transitionDelay: 1, transitionDuration: 1,
        transitionProperty: 1, transitionTimingFunction: 1, contain: 1, direction: 1, textCombineUpright: 1, textOrientation: 1,
        unicodeBidi: 1, willChange: 1, writingMode: 1 };
    var kfProp = function (name) {
        if (name.indexOf('--') === 0) return true;
        if (name.indexOf('-') >= 0) return false;
        if (KF_NOT_ANIMATABLE[name] === 1) return false;
        if (name === 'cssFloat' || name === 'cssOffset') return true;
        var P = global.CSSStyleDeclaration && global.CSSStyleDeclaration.prototype;
        if (!P) return true;
        return name in P || (global.document && global.document.documentElement && name in global.document.documentElement.style);
    };
    function frameOffset(v) {
        if (v === null || v === undefined) return null;
        v = Number(v);
        if (isNaN(v) || !isFinite(v) || v < 0 || v > 1) throw new TypeError('Offsets must be null or in the range [0,1]');
        return v;
    }
    function frameComposite(v) {
        if (v === undefined || v === 'auto') return 'auto';
        v = String(v);
        if (['replace', 'add', 'accumulate'].indexOf(v) < 0) throw new TypeError('Invalid composite');
        return v;
    }
    function distribute(frames) {
        if (!frames.length) return frames;
        var last = -Infinity;
        frames.forEach(function (f) {
            if (f.offset === null) return;
            if (f.offset < last) throw new TypeError('Offsets must be loosely sorted');
            last = f.offset;
        });
        frames.forEach(function (f) { f.computed = f.offset; });
        if (frames.length === 1 && frames[0].computed === null) frames[0].computed = 1;
        if (frames[0].computed === null) frames[0].computed = 0;
        if (frames[frames.length - 1].computed === null) frames[frames.length - 1].computed = 1;
        for (var i = 1; i < frames.length; i++) {
            if (frames[i].computed !== null) continue;
            var k = i;
            while (frames[k].computed === null) k++;
            for (var j = i; j < k; j++)
                frames[j].computed = frames[i - 1].computed + (frames[k].computed - frames[i - 1].computed) * (j - i + 1) / (k - i + 1);
        }
        return frames;
    }
    function parseKeyframes(input) {
        if (input === null || input === undefined) return [];
        if (typeof input !== 'object' && typeof input !== 'function') throw new TypeError('Keyframes must be an object');
        var frames = [], iter = input[Symbol.iterator];
        if (iter !== undefined && iter !== null) {
            if (typeof iter !== 'function') throw new TypeError('Invalid keyframes');
            Array.prototype.slice.call(Array.from(input)).forEach(function (k) {
                if (k === null || k === undefined) k = {};
                if (typeof k !== 'object' && typeof k !== 'function') throw new TypeError('Keyframes must be objects');
                var f = { offset: frameOffset(k.offset), easing: parseEasing(k.easing === undefined ? 'linear' : k.easing),
                          composite: frameComposite(k.composite), props: {} };
                Object.keys(k).sort().forEach(function (name) {
                    if (RESERVED[name] || !kfProp(name)) return;
                    f.props[cssName(name)] = String(k[name]);
                });
                frames.push(f);
            });
            return distribute(frames);
        }
        /* a property-indexed keyframe */
        var byOffset = [];
        var offsets = input.offset, easings = input.easing, composites = input.composite;
        /* (every easing given, used or not, a valid one, else a TypeError: Web Animations "process a keyframes argument") */
        (Array.isArray(easings) ? easings : easings === undefined ? [] : [easings]).forEach(function (e) { parseEasing(e); });
        Object.keys(input).sort().forEach(function (name) {
            if (RESERVED[name] || !kfProp(name)) return;
            var values = input[name];
            values = Array.isArray(values) ? values : [values];
            values.forEach(function (v, i) {
                byOffset.push({ prop: cssName(name), value: String(v), at: values.length === 1 ? 1 : i / (values.length - 1) });
            });
        });
        byOffset.sort(function (a, b) { return a.at - b.at; });
        byOffset.forEach(function (e) {
            var f = frames.length && frames[frames.length - 1]._at === e.at ? frames[frames.length - 1] : null;
            if (!f) { f = { _at: e.at, offset: null, easing: LINEAR, composite: 'auto', props: {} }; frames.push(f); }
            f.props[e.prop] = e.value;
        });
        frames.forEach(function (f, i) {
            if (Array.isArray(offsets)) { if (i < offsets.length) f.offset = frameOffset(offsets[i]); }
            else if (offsets !== undefined && offsets !== null) { if (i === 0) f.offset = frameOffset(offsets); }
            else f.offset = f._at;
            var e = Array.isArray(easings) ? easings[easings.length ? i % easings.length : 0] : easings;
            f.easing = parseEasing(e === undefined ? 'linear' : e);
            var c = Array.isArray(composites) ? composites[composites.length ? i % composites.length : 0] : composites;
            f.composite = frameComposite(c);
        });
        return distribute(frames);
    }
    function pseudoOf(v) {
        if (v === null || v === undefined) return null;
        v = String(v);
        if (!/^::?(before|after|marker|first-line|first-letter|selection|view-transition|checkmark|picker-icon|placeholder|file-selector-button|backdrop|target-text|spelling-error|grammar-error|details-content|highlight\(|part\()/i.test(v))
            throw new global.DOMException('Invalid pseudo-element: ' + v, 'SyntaxError');
        /* (a name ASCII-lowercased, a functional one's argument as given; :before and :after the legacy spellings) */
        var m = /^(::?)([a-zA-Z-]+)(\(.*)?$/.exec(v);
        if (m) v = m[1] + m[2].toLowerCase() + (m[3] || '');
        return v === ':before' ? '::before' : v === ':after' ? '::after' : v;
    }

    /* ---- AnimationEffect, KeyframeEffect ---- */
    function AnimationEffect() { throw new TypeError('Illegal constructor'); }
    function setMethods(proto, methods) {
        Object.keys(methods).forEach(function (n) {
            Object.defineProperty(proto, n, { value: methods[n], writable: true, enumerable: true, configurable: true });
        });
    }
    function setAccessors(proto, list) {
        Object.keys(list).forEach(function (n) {
            Object.defineProperty(proto, n, { get: list[n][0], set: list[n][1], enumerable: true, configurable: true });
        });
    }
    setMethods(AnimationEffect.prototype, {
        getTiming: function () {
            var t = this._t;
            return { delay: t.delay, endDelay: t.endDelay, fill: t.fill, iterationStart: t.iterationStart, iterations: t.iterations,
                     duration: t.duration, direction: t.direction, easing: t.easing };
        },
        getComputedTiming: function () {
            var c = computedTiming(this);
            delete c.phase;
            if (c.fill === 'auto') c.fill = 'none';
            /* (its start within its parent group: none here, 0; Web Animations 2's ComputedEffectTiming.startTime) */
            if (c.startTime === undefined) c.startTime = 0;
            /* (a progress-based animation's times: percentages; its delays as specified) */
            if (progressOf(this._anim)) {
                c.delay = this._t.delay; c.endDelay = this._t.endDelay;
                ['duration', 'activeDuration', 'endTime', 'localTime'].forEach(function (k) { if (c[k] !== null && c[k] !== undefined) c[k] = pct(c[k]); });
            }
            return c;
        },
        updateTiming: function (input) {
            if (progressOf(this._anim) && input && typeof input === 'object' && input.iterations === Infinity)
                throw new TypeError('Effect iterations cannot be Infinity when used with a progress-based timeline');
            this._t = updateTiming(this._t, input);
            /* (the animation's finished state updated now, did seek false: a shortened one finishes in a microtask) */
            if (this._anim) { updateFinished(this._anim, false); changed(this._anim); }
        }
    });
    function KeyframeEffect(target, keyframes, options) {
        if (!new.target) throw new TypeError("Constructor KeyframeEffect requires 'new'");
        if (target instanceof KeyframeEffect && arguments.length === 1) {
            hide(this, '_t', Object.assign({}, target._t));
            hide(this, '_frames', target._frames);
            hide(this, '_target', target._target);
            hide(this, '_pseudo', target._pseudo);
            hide(this, '_composite', target._composite);
            if (target._iterComposite) Object.defineProperty(this, '_iterComposite', { value: target._iterComposite, configurable: true, writable: true });
        } else {
            if (target !== null && !(target instanceof global.Element || (target && typeof target === 'object' && target.nodeType === 1 && typeof target.getAttribute === 'function'))) throw new TypeError('The target must be an Element or null');
            hide(this, '_target', target);
            var opts = typeof options === 'object' && options !== null ? options : null;
            hide(this, '_pseudo', opts ? pseudoOf(opts.pseudoElement) : null);
            hide(this, '_composite', opts && opts.composite !== undefined ? frameComposite(opts.composite) : 'replace');
            /* (iterationComposite, Web Animations 2: replace or accumulate) */
            if (opts && opts.iterationComposite !== undefined) {
                var icv = String(opts.iterationComposite);
                if (icv !== 'replace' && icv !== 'accumulate') throw new TypeError("Failed to construct 'KeyframeEffect': The provided value '" + icv + "' is not a valid enum value of type IterationCompositeOperation.");
                Object.defineProperty(this, '_iterComposite', { value: icv, configurable: true, writable: true });
            }
            hide(this, '_t', timingOf(options));
            hide(this, '_frames', parseKeyframes(keyframes));
        }
        hide(this, '_anim', null);
        hide(this, '_values', null);
    }
    KeyframeEffect.prototype = Object.create(AnimationEffect.prototype, { constructor: { value: KeyframeEffect, writable: true, configurable: true } });
    setMethods(KeyframeEffect.prototype, {
        getKeyframes: function () {
            if (this._anim && this._anim._an !== undefined && !this._frames.length) return cssKeyframes(this._target, this._anim._an);
            /* (a transition's: its two ends, linear) */
            if (this._anim && this._anim._tp !== undefined && !this._frames.length && this._anim._rec) {
                var ends = rowOp(8, this._anim._rec.row, this._anim._rec.gen);
                if (!ends) return [];
                var nm = idlName(this._anim._tp);
                var f0 = { offset: 0, computedOffset: 0, easing: 'linear', composite: 'auto' }, f1 = { offset: 1, computedOffset: 1, easing: 'linear', composite: 'auto' };
                f0[nm] = ends[1]; f1[nm] = ends[2];
                return [f0, f1];
            }
            var comp = this._composite;
            return this._frames.map(function (f) {
                var o = { offset: f.offset, computedOffset: f.computed, easing: f.easing.text, composite: f.composite };
                Object.keys(f.props).forEach(function (p) { o[idlName(p)] = f.props[p]; });
                return o;
            });
        },
        setKeyframes: function (keyframes) {
            this._frames = parseKeyframes(keyframes);
            this._values = null;
            if (this._anim) changed(this._anim);
        }
    });
    setAccessors(KeyframeEffect.prototype, {
        target: [function () { return this._target; }, function (v) {
            if (v !== null && !(v instanceof global.Element || (v && typeof v === 'object' && v.nodeType === 1 && typeof v.getAttribute === 'function'))) throw new TypeError('The target must be an Element or null');
            var was = this._target;
            this._target = v;
            this._values = null;
            if (was) dirtyTargets.add(was);
            if (this._anim) changed(this._anim);
        }],
        pseudoElement: [function () { return this._pseudo; }, function (v) {
            this._pseudo = pseudoOf(v);
            if (this._anim) changed(this._anim);
        }],
        composite: [function () { return this._composite; }, function (v) {
            v = String(v);
            if (['replace', 'add', 'accumulate'].indexOf(v) < 0) throw new TypeError('Invalid composite');
            this._composite = v;
            if (this._anim) changed(this._anim);
        }]
    });

    /* The value effect gives each property at its progress: added to out. */
    /* (a frame's values by longhand: a longhand given outright over a shorthand's) */
    function frameLonghands(f) {
        if (f.long) return f.long;
        var out = {}, ks = Object.keys(f.props), rest = [];
        ks.forEach(function (k) {
            if (k.indexOf('--') === 0 || k === 'all' || !global.__cyberCssIsShorthand(k)) { rest.push(k); return; }
            var e = global.__cyberCssExpand(k, f.props[k]);
            if (e) Object.keys(e).forEach(function (l) { out[l] = e[l]; });
            else out[k] = f.props[k];
        });
        rest.forEach(function (k) { out[k] = f.props[k]; });
        return f.long = out;
    }
    /* (an effect's properties and each one's keyframe points: made once for its keyframes and composite, not at
     * each sample -- a running animation is sampled every frame, and again at each style read of its element after
     * a change.  A CSS transition's kept keyframes get a new easing in place: theirs made each time) */
    function samplePoints(effect) {
        var frames = effect._frames, css = !!(effect._anim && effect._anim._cssEffect);
        var c = effect._sPts;
        if (!css && c && waFast() && c.frames === frames && c.n === frames.length && c.comp === effect._composite) return c.list;
        var props = {}, list = [];
        frames.forEach(function (f) { Object.keys(frameLonghands(f)).forEach(function (p) { props[p] = true; }); });
        Object.keys(props).forEach(function (prop) {
            if (NOT_ANIMATABLE.test(prop)) return;
            var fl = frames.filter(function (f) { return prop in f.long; });
            var first = fl[0], last = fl[fl.length - 1];
            /* (the missing ends: the underlying value) */
            var pts = fl.map(function (f) {
                return { at: f.computed, value: f.long[prop], easing: f.easing, composite: f.composite === 'auto' ? effect._composite : f.composite };
            });
            if (first.computed !== 0) pts.unshift({ at: 0, value: null, easing: LINEAR, composite: 'add' });
            if (last.computed !== 1) pts.push({ at: 1, value: null, easing: LINEAR, composite: 'add' });
            list.push({ prop: prop, pts: pts });
        });
        if (!css) hide(effect, '_sPts', { frames: frames, n: frames.length, comp: effect._composite, list: list });
        return list;
    }
    function sampleEffect(effect, progress, out, el) {
        samplePoints(effect).forEach(function (pp) {
            var prop = pp.prop, pts = pp.pts;
            var i = 1;
            if (progress >= 1 && pts[pts.length - 1].at === 1) i = pts.length - 1;
            else while (i < pts.length - 1 && progress >= pts[i].at) i++;
            /* (keyframes at one offset: the last one before it, the first after) */
            var a = pts[i - 1], b = pts[i];
            var span = b.at - a.at, local = span > 0 ? (progress - a.at) / span : 1;
            var eased = a.easing.fn(local);
            var under = function () {
                if (out.has(prop)) return out.get(prop);
                return baseValue(effect, el, prop);
            };
            var resolve = function (p) {
                var u = p.value === null ? under() : resolved(effect, el, prop, p.value);
                if (p.value !== null && (p.composite === 'add' || p.composite === 'accumulate')) u = addValues(prop, under(), u, p.composite);
                return u;
            };
            var ends = /color/.test(prop) && !!wideColorPairs(a.value === null ? under() : resolve(a), b.value === null ? under() : resolve(b)) || (prop === 'transform' && a.value !== b.value) || prop === 'translate' || prop === 'rotate' || prop === 'scale' || prop === 'offset-rotate' || prop === 'aspect-ratio' || prop === 'border-spacing' || (RULE_LIST.test(prop) && /,/.test(String(a.value) + String(b.value))) || prop === 'border-shape' || /^(border-image|mask-border)-(slice|width|outset)$/.test(prop) || prop === 'filter' || prop === 'backdrop-filter' || REPEATABLE.test(prop) || prop === 'box-shadow' || prop === 'text-shadow' || SHAPE_PROP.test(prop) || prop === 'vertical-align' || prop === 'stroke-dasharray' ||
                       (SIZE_PROP.test(prop) && (/calc-size\(|^\s*(auto|min-content|max-content|fit-content|stretch|initial|unset)\s*$/i.test(String(a.value)) || /calc-size\(|^\s*(auto|min-content|max-content|fit-content|stretch|initial|unset)\s*$/i.test(String(b.value))) && !/^\s*none\s*$/i.test(String(a.value)) && !/^\s*none\s*$/i.test(String(b.value)));
            /* (an inset that's auto doesn't go between) */
            var autoish = function (v) { return v !== null && /^\s*(auto|initial|unset|revert|revert-layer)\s*$/i.test(v); };
            if (/^(top|right|bottom|left)$/.test(prop) && (autoish(a.value) || autoish(b.value))) {
                out.set(prop, eased < 0.5 ? resolve(a) : resolve(b));
                return;
            }
            /* (sizes that don't interpolate: the nearer keyframe) */
            /* (a keyframe added to what is under it: as that sum) */
            var sized = function (p) { return p.value === null ? under() : p.composite === 'add' || p.composite === 'accumulate' ? resolve(p) : p.value; };
            if (SIZE_PROP.test(prop) && !sizesInterpolate(el, prop, sized(a), sized(b))) {
                out.set(prop, eased < 0.5 ? resolve(a) : resolve(b));
                return;
            }
            var spw = SIZE_PROP.test(prop) ? sizePctIndefinite(el, prop, resolve(a), resolve(b), a.value, b.value) : null;
            if (spw) out.set(prop, interpolate(prop, spw[0], spw[1], eased));
            else out.set(prop, eased === 0 && !ends ? resolve(a) : eased === 1 && !ends ? resolve(b) : interpolate(prop, sizeResolved(el, prop, resolve(a)), sizeResolved(el, prop, resolve(b)), eased));
            /* (iteration composite accumulate: the last keyframe's value added once for each iteration before this one) */
            if (effect._iterComposite === 'accumulate') {
                var itn = 0;
                try { itn = effect.getComputedTiming().currentIteration || 0; } catch (e) { itn = 0; }
                if (itn > 0 && itn < 1e4) {
                    var lp = pts[pts.length - 1], endv = lp.value === null ? under() : resolve(lp), acc = out.get(prop);
                    for (var ik = 0; ik < itn && ik < 64; ik++) acc = addValues(prop, acc, endv, 'accumulate');
                    out.set(prop, acc);
                }
            }
        });
    }
    function baseValue(effect, el, prop) {
        var base = effect._values && effect._values.base;
        if (!base) return global.getComputedStyle(el).getPropertyValue(prop);
        /* (a transform as its functions where it was written inline: accumulate pairs them) */
        if (!(prop in base) && prop === 'transform' && el.style && el.style.getPropertyValue('transform')) base[prop] = el.style.getPropertyValue('transform');
        if (!(prop in base)) base[prop] = readWith(el, prop, null);
        return base[prop];
    }
    function resolved(effect, el, prop, value) {
        if (!effect._values) effect._values = { base: {}, read: {} };
        if (!needsResolving(prop, value)) return value;
        var key = prop + ':' + value, read = effect._values.read;
        /* (relative to its font or its box: what those are now part of it) */
        if (/\d(r?em|ex|ch|r?lh|cap|ic)\b|%/.test(String(value))) {
            /* (as the last layout had them: a sample each frame needn't lay out
             * again for its key, and the frame's layout brings a change in) */
            var laid = inTick && global.__cyberLaidBox ? global.__cyberLaidBox(el) : null;
            if (laid !== null) key += '|' + laid;
            else {
                var cs_ = global.getComputedStyle(el);
                key += '|' + cs_.fontSize + '|' + cs_.lineHeight + '|' + el.offsetWidth + 'x' + el.offsetHeight;
            }
        }
        /* (currentcolor: the element's color now; inherit: the parent's value now) */
        if (/currentcolor/i.test(String(value))) key += '|c:' + global.__cyberComputedValue(el, 'color', false, true);
        if (/^\s*inherit\s*$/i.test(String(value)) || (/^\s*unset\s*$/i.test(String(value)))) {
            var pe = el.parentElement;
            if (pe) { try { key += '|p:' + global.getComputedStyle(pe).getPropertyValue(prop); } catch (e) { } }
        }
        if (!(key in read)) {
            var v = readWith(el, prop, value);
            read[key] = v || value;
        }
        return read[key];
    }

    /* ---- applying: each target's effects, in order ---- */
    var animations = new Set(), dirtyTargets = new Set(), byTarget = new Map(), sequence = 0;
    var running = new Set(), events = [], applying = 0;
    /* (animations on a progress-based timeline: sampled again whenever the timeline moves, scrolled, whatever their
     * play state was last frame; finished at one end, they run again scrolled back) */
    var progressLinked = new Set();
    /* (animations that give no value and can't start to without a call on them: idle, or finished with nothing
     * filling -- out of animations, which every update and every target's style walks, until a call changes them
     * (schedule).  YouTube animates one canvas again and again: each finished animation stayed in the set, and each
     * frame walked them all for that canvas, ~300 ms of a playlist switch.  CYBER_WA_FAST=0: kept, and sampled, as before) */
    var dormant = new Set(), waFast_ = -1;
    function waFast() {
        if (waFast_ < 0) waFast_ = typeof global.__cyberEnvFlag !== 'function' || global.__cyberEnvFlag('WA_FAST', true) ? 1 : 0;
        return waFast_ === 1;
    }
    function wakeDormant(anim) { if (dormant.size && dormant.delete(anim)) animations.add(anim); }
    function parkDormant() {
        if (animations.size < 4 || !waFast()) return;
        animations.forEach(function (a) {
            if (running.has(a) || progressLinked.has(a) || awaitingEnd.has(a) || a._pendingPlay || a._pendingPause) return;
            if (a._timeline && a._timeline._progress) return;
            var st = a.playState;
            if (st !== 'idle' && st !== 'finished') return;
            if (st === 'finished' && a._effect) {
                var c = computedTiming(a._effect);
                if (c.progress !== null) return;
            }
            animations.delete(a);
            dormant.add(a);
        });
    }
    function relevantOf(anim) {
        var e = anim._effect;
        return !!(e && e._target && !e._pseudo);
    }
    /* ---- What the tab's compositor can move without the page's frames (proc/tab_main.c slots) ----
     * One running animation on an element, on the document's timeline at rate 1, of transform and opacity
     * alone, every keyframe replacing (none left to the underlying value): the engine is told (__cyberAnimSlot),
     * lays the element out at rest and samples it ahead (__cyberWebAnimSampleAt) for the compositor, as
     * Chrome runs such an animation off the main thread; its style here still follows it, for script. */
    var slotted = new Map();
    function slotInfo(el, list) {
        if (list.length !== 1) return null;
        var a = list[0], e = a._effect;
        if (!e || e._pseudo || a._rate !== 1 || a._hold !== null || a._start === null || !a._timeline || a._timeline._progress) return null;
        if (a._timeline !== global.document.timeline) return null;
        var props = 0, ok = true;
        var byProp = {}, still = {};
        /* (another property the same in every keyframe: nothing of it moves, the element laid out with it as it
         *  is.  Angular's response entry, opacity 0 to 1 with height "0" to "0px", ran on the main thread, a
         *  layout each frame.  CYBER: __cyberSlotStill = false, not) */
        var stillOk = global.__cyberSlotStill !== false;
        function norm(v) { v = String(v).trim().toLowerCase(); return /^[-+]?0+(\.0*)?(px|em|rem|%|vh|vw)?$/.test(v) ? '0' : v; }
        (e._frames || []).forEach(function (fr) {
            var long = frameLonghands(fr);
            Object.keys(long).forEach(function (p) {
                if (p === 'transform') props |= 1; else if (p === 'opacity') props |= 2;
                else if (!stillOk) ok = false;
                else { var nv = norm(long[p]); if (!(p in still)) still[p] = nv; else if (still[p] !== nv) ok = false; }
                var comp = fr.composite === 'auto' || fr.composite === undefined ? e._composite : fr.composite;
                if (comp && comp !== 'replace') ok = false;
                (byProp[p] = byProp[p] || []).push(fr.computed);
            });
        });
        if (!ok || !props) return null;
        for (var p in byProp) { var at = byProp[p]; if (at[0] !== 0 || at[at.length - 1] !== 1) return null; }
        var c = computedTiming(e);
        if (c.phase !== 'active' || !(c.duration > 16)) return null;
        if (c.iterations === Infinity) {
            if (c.iterationStart) return null;
            return [c.duration * (/alternate/.test(c.direction) ? 2 : 1), 1, props, 'L' + c.duration];
        }
        var remain = c.delay + c.activeDuration - c.localTime;
        if (!(remain > 16) || remain > 30000) return null;
        return [remain, 0, props, 'E' + Math.round(a._start + c.delay + c.activeDuration)];
    }
    function slotNote(el, list) {
        if (typeof global.__cyberAnimSlot !== 'function') return;
        var info = null;
        try { info = slotInfo(el, list); } catch (e) { info = null; }
        var key = info ? info[3] : '';
        if (key === (slotted.get(el) || '')) return;
        if (info) slotted.set(el, key); else slotted.delete(el);
        global.__cyberAnimSlot(el, info ? info[0] : -1, info ? info[1] : 0, info ? info[2] : 0);
    }
    expose('__cyberWebAnimSampleAt', function (el, dt) {
        var keepEl = tfEl, keepShift = nowShift;
        try {
            tfEl = el;
            nowShift = +dt || 0;
            var list = [];
            animations.forEach(function (a) { if (a._effect && a._effect._target === el && !a._effect._pseudo && a._replace !== 'removed') list.push(a); });
            list.sort(function (x, y) { return x._seq - y._seq; });
            var values = new Map();
            list.forEach(function (a) {
                if (!a._effect._values) a._effect._values = { base: {}, read: {} };
                var c = computedTiming(a._effect);
                if (c.progress === null) return;
                sampleEffect(a._effect, c.progress, values, el);
            });
            var text = '';
            values.forEach(function (v, p) { text += p + ': ' + v + '; '; });
            return text;
        } catch (e) {
            return null;
        } finally {
            tfEl = keepEl;
            nowShift = keepShift;
        }
    });
    /* (the same at each of dts, its animations found once: a slot's curve is tens of samples) */
    expose('__cyberWebAnimSampleMany', function (el, dts) {
        var keepEl = tfEl, keepShift = nowShift;
        try {
            var list = [];
            animations.forEach(function (a) { if (a._effect && a._effect._target === el && !a._effect._pseudo && a._replace !== 'removed') list.push(a); });
            list.sort(function (x, y) { return x._seq - y._seq; });
            var out = [];
            for (var i = 0; i < dts.length; i++) {
                tfEl = el;
                nowShift = +dts[i] || 0;
                var values = new Map(), text = '';
                for (var q = 0; q < list.length; q++) {
                    var a = list[q];
                    if (!a._effect._values) a._effect._values = { base: {}, read: {} };
                    var c = computedTiming(a._effect);
                    if (c.progress === null) continue;
                    sampleEffect(a._effect, c.progress, values, el);
                }
                values.forEach(function (v, p) { text += p + ': ' + v + '; '; });
                out.push(text);
            }
            return out;
        } catch (e) {
            return null;
        } finally {
            tfEl = keepEl;
            nowShift = keepShift;
        }
    });
    function applyTarget(el) {
        applying++;
        try { applyTargetNow(el); } finally { applying--; }
    }
    function applyTargetNow(el) {
        tfEl = el;
        tfLast.delete(el);
        var list = [];
        animations.forEach(function (a) { if (a._effect && a._effect._target === el && !a._effect._pseudo && a._replace !== 'removed') list.push(a); });
        list.sort(function (x, y) { return x._seq - y._seq; });
        var values = new Map();
        /* (what is underneath is read without what is on top) */
        list.forEach(function (a) { if (!a._effect._values) a._effect._values = { base: {}, read: {} }; });
        list.forEach(function (a) {
            var c = computedTiming(a._effect);
            if (c.progress === null) return;
            sampleEffect(a._effect, c.progress, values, el);
        });
        var text = '';
        values.forEach(function (v, p) { text += p + ': ' + v + '; '; });
        setStyle(el, text || null);
        slotNote(el, list);
        /* (sampled: its style read again later samples it again if the document changed since, getComputedStyle below) */
        if (list.length && !el.__cyberWAT) hide(el, '__cyberWAT', true);
        else if (!list.length && el.__cyberWAT) hide(el, '__cyberWAT', false);
        if (typeof global.__cyberDomStamp === 'function') hide(el, '__cyberWAStamp', global.__cyberDomStamp());
        applyPseudoBox(el, ['::before'], 1, '__cyberBfAnim');
        applyPseudoBox(el, ['::checkmark'], 3, '__cyberCmAnim');
        applyPseudoBox(el, ['::after'], 2, '__cyberAfAnim');
        applyPseudoBox(el, ['::picker-icon'], -1, '__cyberPiAnim');
        /* (its ::marker's: a style of the marker's own) */
        var mk = [];
        animations.forEach(function (a) { if (a._effect && a._effect._target === el && a._effect._pseudo === '::marker') mk.push(a); });
        if (!mk.length && !el.__cyberMkAnim) return;
        mk.sort(function (x, y) { return x._seq - y._seq; });
        var mv = new Map();
        mk.forEach(function (a) { if (!a._effect._values) a._effect._values = { base: {}, read: {} }; });
        mk.forEach(function (a) {
            var c = computedTiming(a._effect);
            if (c.progress === null) return;
            sampleEffect(a._effect, c.progress, mv, el);
        });
        var mt = '';
        mv.forEach(function (v, p) { mt += p + ': ' + v + '; '; });
        hide(el, '__cyberMkAnim', !!mt);
        setStyle(el, mt || null, 5);
    }
    /* (its ::before's (::checkmark's, an option's ::before here) or ::after's: a style of that box's own) */
    function applyPseudoBox(el, names, ch, flag) {
        var pl = [];
        animations.forEach(function (a) { if (a._effect && a._effect._target === el && names.indexOf(a._effect._pseudo) >= 0) pl.push(a); });
        if (!pl.length && !el[flag]) return;
        pl.sort(function (x, y) { return x._seq - y._seq; });
        var pv = new Map();
        pl.forEach(function (a) { if (!a._effect._values) a._effect._values = { base: {}, read: {} }; });
        pl.forEach(function (a) {
            var c = computedTiming(a._effect);
            if (c.progress === null) return;
            sampleEffect(a._effect, c.progress, pv, el);
        });
        var pt = '';
        pv.forEach(function (v, p) { pt += p + ': ' + v + '; '; });
        hide(el, flag, !!pt);
        if (ch < 0) { if (typeof global.__cyberPickerIconStyle === 'function') global.__cyberPickerIconStyle(el, pt); return; }
        setStyle(el, pt || null, ch);
    }
    /* (Web Animations "responsive": an animated element's values are its context's now, its font size, its parent's,
     * what is under them; its style read after a change: sampled again first) */
    (function () {
        var nGCS = global.getComputedStyle;
        if (typeof nGCS !== 'function' || typeof global.__cyberDomStamp !== 'function') return;
        var w = { getComputedStyle: function (el) {
            if (el && el.__cyberWAT && !applying && el.__cyberWAStamp !== global.__cyberDomStamp()) {
                try {
                    animations.forEach(function (a) { if (a._effect && a._effect._target === el && a._effect._values) a._effect._values.base = {}; });
                    applyTarget(el);
                } catch (e) { }
            }
            return nGCS.apply(this, arguments);
        } }.getComputedStyle;
        Object.defineProperty(w, 'length', { value: nGCS.length });
        Object.defineProperty(global, 'getComputedStyle', { value: w, writable: true, enumerable: true, configurable: true });
    })();
    function applyDirty() {
        if (!dirtyTargets.size) return;
        var targets = Array.from(dirtyTargets);
        dirtyTargets.clear();
        targets.forEach(applyTarget);
    }
    function changed(anim) {
        wakeDormant(anim);
        if (anim._effect && anim._effect._target) dirtyTargets.add(anim._effect._target);
        applyDirty();
        schedule(anim);
    }
    function schedule(anim) {
        wakeDormant(anim);
        var state = anim.playState;
        if (anim._timeline && anim._timeline._progress && state !== 'idle') { if (!progressLinked.has(anim)) { progressLinked.add(anim); wake(); } }
        if (anim._pendingPlay || anim._pendingPause || state === 'running') {
            running.add(anim);
            wake();
        } else {
            running.delete(anim);
            /* (finished, seeked or changed while not running: replacement checked at the next update) */
            if (state === 'finished') wake();
        }
    }
    function resolveWith(holder, name, value) {
        var d = holder[name];
        d.settled = true;
        d.resolve(value);
    }
    function deferred() {
        var d = { settled: false };
        d.promise = new Promise(function (res, rej) { d.resolve = res; d.reject = rej; });
        d.promise.catch(noop);
        return d;
    }

    /* ---- timelines ---- */
    function AnimationTimeline() { throw new TypeError('Illegal constructor'); }
    setAccessors(AnimationTimeline.prototype, {
        currentTime: [function () { return (typeof global.__cyberTimelineNow === 'function' ? global.__cyberTimelineNow() : global.performance.now()) + nowShift - (this._origin || 0); }, undefined]
    });
    function DocumentTimeline(options) {
        if (!new.target) throw new TypeError("Constructor DocumentTimeline requires 'new'");
        hide(this, '_origin', options && options.originTime !== undefined ? Number(options.originTime) : 0);
    }
    DocumentTimeline.prototype = Object.create(AnimationTimeline.prototype, { constructor: { value: DocumentTimeline, writable: true, configurable: true } });
    var defaultTimeline = new DocumentTimeline();
    Object.defineProperty(AnimationTimeline.prototype, 'duration', { enumerable: true, configurable: true,
        get: function () { return this._progress ? pct(100) : null; } });
    function pct(v) { return global.CSS && global.CSS.percent ? global.CSS.percent(v) : v; }
    /* (a scroller's axis: vertical or not, by the axis and its writing mode) */
    function vertAxis(el, axis) {
        if (axis === 'y') return true;
        if (axis === 'x') return false;
        var wm = '';
        try { wm = global.getComputedStyle(el).writingMode || ''; } catch (e) { }
        var verticalWm = /^vertical|^sideways/.test(wm);
        return axis === 'inline' ? verticalWm : !verticalWm;
    }
    function isScroller(el) {
        var d = el.ownerDocument;
        if (el === d.scrollingElement || el === d.documentElement) return true;
        try {
            var cs = global.getComputedStyle(el);
            if (cs.display === 'none') return false;
            return /auto|scroll|hidden/.test(cs.overflowX + ' ' + cs.overflowY);
        } catch (e) { return false; }
    }
    function scrollRange(el, vert) {
        var d = el.ownerDocument, root = el === d.scrollingElement || el === d.documentElement;
        var max = vert ? el.scrollHeight - el.clientHeight : el.scrollWidth - el.clientWidth;
        if (root) {
            var se = d.scrollingElement || d.documentElement;
            max = vert ? se.scrollHeight - (d.defaultView ? d.defaultView.innerHeight : se.clientHeight) : se.scrollWidth - (d.defaultView ? d.defaultView.innerWidth : se.clientWidth);
            if (!(max > 0)) max = vert ? se.scrollHeight - se.clientHeight : se.scrollWidth - se.clientWidth;
        }
        var pos = root ? (vert ? (d.defaultView.scrollY || (d.scrollingElement || d.documentElement).scrollTop) : (d.defaultView.scrollX || (d.scrollingElement || d.documentElement).scrollLeft))
                       : (vert ? el.scrollTop : el.scrollLeft);
        return { max: max, pos: Math.abs(pos) };
    }
    function ScrollTimeline(options) {
        if (!new.target) throw new TypeError("Failed to construct 'ScrollTimeline': Please use the 'new' operator");
        if (options !== undefined && options !== null && typeof options !== 'object') throw new TypeError("Failed to construct 'ScrollTimeline': The provided value is not of type 'ScrollTimelineOptions'.");
        options = options || {};
        var src = options.source;
        if (src === undefined) src = global.document ? global.document.scrollingElement : null;
        if (src !== null && !(global.Element && src instanceof global.Element)) throw new TypeError("Failed to construct 'ScrollTimeline': Failed to read the 'source' property from 'ScrollTimelineOptions': The provided value is not of type 'Element'.");
        var axis = options.axis === undefined ? 'block' : String(options.axis);
        if (['block', 'inline', 'x', 'y'].indexOf(axis) < 0) throw new TypeError("Failed to construct 'ScrollTimeline': The provided value '" + axis + "' is not a valid enum value of type ScrollAxis.");
        hide(this, '_source', src);
        hide(this, '_axis', axis);
        hide(this, '_progress', true);
    }
    ScrollTimeline.prototype = Object.create(AnimationTimeline.prototype, { constructor: { value: ScrollTimeline, writable: true, configurable: true } });
    Object.defineProperty(ScrollTimeline.prototype, '_pct', { configurable: true, value: function () {
        var el = this._source;
        if (!el || !el.isConnected || !isScroller(el)) return null;
        var r = scrollRange(el, vertAxis(el, this._axis));
        if (!(r.max > 0)) return null;
        return Math.min(Math.max(r.pos / r.max * 100, 0), 100);
    } });
    setAccessors(ScrollTimeline.prototype, {
        source: [function () { if (!(this instanceof ScrollTimeline)) throw new TypeError('Illegal invocation'); return this._source; }, undefined],
        axis: [function () { if (!(this instanceof ScrollTimeline)) throw new TypeError('Illegal invocation'); return this._axis; }, undefined],
        currentTime: [function () { var v = this._pct(); return v === null ? null : pct(v); }, undefined]
    });
    Object.defineProperty(ScrollTimeline.prototype, Symbol.toStringTag, { value: 'ScrollTimeline', configurable: true });
    /* (a view timeline: its subject's visibility in its nearest scroller, the cover range) */
    function nearestScroller(el) {
        var d = el.ownerDocument;
        for (var p = el.parentElement; p; p = p.parentElement) {
            if (p === d.documentElement || p === d.body) break;
            if (isScroller(p)) return p;
        }
        return d.scrollingElement || d.documentElement;
    }
    function insetOf(v) {
        if (v === undefined || v === 'auto') return [0, 0];
        var parts = Array.isArray(v) ? v : String(v).trim().split(/\s+/);
        var px = function (x) {
            if (x === 'auto' || x === undefined) return 0;
            if (global.CSSUnitValue && x instanceof global.CSSUnitValue) return x.unit === 'px' ? x.value : 0;
            var m = /^(-?[\d.]+)px$/.exec(String(x));
            if (m) return Number(m[1]);
            if (/^0$/.test(String(x))) return 0;
            throw new TypeError('Invalid inset');
        };
        return [px(parts[0]), px(parts.length > 1 ? parts[1] : parts[0])];
    }
    function ViewTimeline(options) {
        if (!new.target) throw new TypeError("Failed to construct 'ViewTimeline': Please use the 'new' operator");
        options = options || {};
        var subj = options.subject;
        if (subj !== undefined && subj !== null && !(global.Element && subj instanceof global.Element)) throw new TypeError("Failed to construct 'ViewTimeline': The provided value is not of type 'Element'.");
        var axis = options.axis === undefined ? 'block' : String(options.axis);
        if (['block', 'inline', 'x', 'y'].indexOf(axis) < 0) throw new TypeError("Failed to construct 'ViewTimeline': The provided value '" + axis + "' is not a valid enum value of type ScrollAxis.");
        hide(this, '_subject', subj || null);
        hide(this, '_axis', axis);
        hide(this, '_inset', insetOf(options.inset));
        hide(this, '_progress', true);
    }
    ViewTimeline.prototype = Object.create(ScrollTimeline.prototype, { constructor: { value: ViewTimeline, writable: true, configurable: true } });
    Object.defineProperty(ViewTimeline.prototype, '_range', { configurable: true, value: function () {
        var el = this._subject;
        if (!el || !el.isConnected) return null;
        var sc = nearestScroller(el), d = el.ownerDocument;
        if (!sc) return null;
        var vert = vertAxis(sc, this._axis), root = sc === d.scrollingElement || sc === d.documentElement;
        var r = scrollRange(sc, vert);
        var er = el.getBoundingClientRect(), sr = root ? { top: 0, left: 0 } : sc.getBoundingClientRect();
        var off = vert ? er.top - sr.top - (root ? 0 : sc.clientTop) + r.pos : er.left - sr.left - (root ? 0 : sc.clientLeft) + r.pos;
        var size = vert ? er.height : er.width;
        var view = root ? (vert ? d.defaultView.innerHeight : d.defaultView.innerWidth) : (vert ? sc.clientHeight : sc.clientWidth);
        var start = off - view + this._inset[1], end = off + size - this._inset[0];
        return { start: start, end: end, pos: r.pos, max: r.max, size: size, view: view };
    } });
    Object.defineProperty(ViewTimeline.prototype, '_pct', { configurable: true, value: function () {
        var g = this._range();
        if (!g || !(g.end > g.start)) return null;
        return (g.pos - g.start) / (g.end - g.start) * 100;
    } });
    setAccessors(ViewTimeline.prototype, {
        subject: [function () { return this._subject; }, undefined],
        source: [function () { return this._subject && this._subject.isConnected ? nearestScroller(this._subject) : null; }, undefined],
        startOffset: [function () { var g = this._range(); return global.CSS.px(g ? g.start : 0); }, undefined],
        endOffset: [function () { var g = this._range(); return global.CSS.px(g ? g.end : 0); }, undefined]
    });
    Object.defineProperty(ViewTimeline.prototype, Symbol.toStringTag, { value: 'ViewTimeline', configurable: true });
    /* (a time given to an animation, a CSSNumberish: a progress-based one's a percentage, a document timeline's milliseconds) */
    function timeIn(anim, v) {
        if (v === null || v === undefined) return null;
        var prog = progressOf(anim);
        if (global.CSSNumericValue && v instanceof global.CSSNumericValue) {
            var u = v.unit, x = v.value;
            if (u === undefined) throw new TypeError('The time must be a single unit value');
            if (prog) { if (u !== 'percent') throw new TypeError("CSSNumericValue must be a percentage for progress based animations."); return x; }
            if (u === 'ms') return x;
            if (u === 's') return x * 1000;
            throw new TypeError("CSSNumericValue must be either a number or a time value for time based animations.");
        }
        if (prog) throw new TypeError("CSSNumericValue must be a percentage for progress based animations.");
        return Number(v);
    }
    function timeOut(anim, v) { return v === null || v === undefined || !progressOf(anim) ? v : pct(v); }

    /* ---- Animation ---- */
    var ET = global.EventTarget;
    function Animation(effect, timeline) {
        if (!new.target) throw new TypeError("Constructor Animation requires 'new'");
        var self = this;
        if (effect !== null && effect !== undefined && !(effect instanceof AnimationEffect)) throw new TypeError('Invalid effect');
        hide(self, '_listeners', {});
        hide(self, '_effect', null);
        hide(self, '_timeline', timeline === undefined ? defaultTimeline : timeline);
        hide(self, '_start', null);
        hide(self, '_hold', null);
        hide(self, '_rate', 1);
        hide(self, '_pendingRate', null);
        hide(self, '_pendingPlay', false);
        hide(self, '_pendingPause', false);
        hide(self, '_seq', ++sequence);
        hide(self, '_ready', deferred());
        self._ready.settled = true;
        self._ready.resolve(self);
        hide(self, '_finished', deferred());
        hide(self, '_finishedSeen', false);
        hide(self, '_replace', 'active');
        self.id = '';
        self.onfinish = null;
        self.oncancel = null;
        self.onremove = null;
        animations.add(self);
        if (effect) attachEffect(self, effect);
    }
    Animation.prototype = Object.create(ET ? ET.prototype : Object.prototype, { constructor: { value: Animation, writable: true, configurable: true } });
    /* (the events of an Animation, on a plain object rather than a native target) */
    setMethods(Animation.prototype, {
        addEventListener: function (type, fn, opts) {
            if (!fn) return;
            var l = this._listeners[type] = this._listeners[type] || [];
            var once = !!(opts && typeof opts === 'object' && opts.once);
            if (!l.some(function (e) { return e.fn === fn; })) l.push({ fn: fn, once: once });
        },
        removeEventListener: function (type, fn) {
            var l = this._listeners[type];
            if (l) this._listeners[type] = l.filter(function (e) { return e.fn !== fn; });
        },
        dispatchEvent: function (ev) {
            var type = ev.type, self = this, on = self['on' + type];
            Object.defineProperty(ev, 'target', { value: self, configurable: true });
            Object.defineProperty(ev, 'currentTarget', { value: self, configurable: true });
            if (typeof on === 'function') on.call(self, ev);
            (self._listeners[type] || []).slice().forEach(function (e) {
                if (e.once) self.removeEventListener(type, e.fn);
                if (typeof e.fn === 'function') e.fn.call(self, ev);
                else if (e.fn && typeof e.fn.handleEvent === 'function') e.fn.handleEvent(ev);
            });
            return !ev.defaultPrevented;
        }
    });
    function attachEffect(anim, effect) {
        wakeDormant(anim);
        if (effect._anim && effect._anim !== anim) effect._anim._effect = null;
        if (anim._effect) anim._effect._anim = null;
        anim._effect = effect;
        effect._anim = anim;
    }
    function timelineTime(anim) {
        var t = anim._timeline;
        return t ? (t._progress ? t._pct() : t.currentTime) : null;
    }
    function currentOf(anim) {
        if (anim._hold !== null) return anim._hold;
        var now = timelineTime(anim);
        if (anim._start === null || now === null) return null;
        return (now - anim._start) * anim._rate;
    }
    function endOf(anim) { return anim._effect ? computedEnd(anim._effect) : 0; }
    function computedEnd(effect) {
        var an = effect._anim, t = an && an._timeline && an._timeline._progress ? effTiming(effect) : effect._t, dur = t.duration === 'auto' ? 0 : t.duration;
        var active = t.iterations === 0 || dur === 0 ? 0 : dur * t.iterations;
        return Math.max(t.delay + active + t.endDelay, 0);
    }
    function pending(anim) { return anim._pendingPlay || anim._pendingPause; }
    function newReady(anim) {
        if (anim._ready.settled) anim._ready = deferred();
    }
    /* "update the finished state" */
    function updateFinished(anim, didSeek, syncNotify) {
        var cur = currentOf(anim), now = timelineTime(anim);
        if (cur !== null && anim._start !== null && !pending(anim)) {
            var end = endOf(anim);
            if (anim._rate > 0 && cur >= end) {
                var was = anim._prevTime;
                anim._hold = didSeek ? cur : (was === undefined || was === null ? end : Math.max(was, end));
            } else if (anim._rate < 0 && cur <= 0) {
                var w = anim._prevTime;
                anim._hold = didSeek ? cur : (w === undefined || w === null ? 0 : Math.min(w, 0));
            } else if (anim._rate !== 0 && now !== null) {
                if (didSeek && anim._hold !== null) anim._start = now - anim._hold / anim._rate;
                anim._hold = null;
            }
        }
        anim._prevTime = currentOf(anim);
        if (anim.playState === 'finished') {
            if (!anim._finishedSeen && (!pending(anim) || syncNotify)) {
                anim._finishedSeen = true;
                var d = anim._finished;
                /* (synchronously notified, finish(): the promise resolved now, Web Animations "update an animation's finished
                 * state" step 6) */
                if (syncNotify && !d.settled) resolveWith(anim, '_finished', anim);
                /* (the finish notification steps: the promise in a microtask, the finish event with the update's
                 * events, after replaced animations are removed) */
                global.queueMicrotask(function () {
                    if (anim._finished === d && !d.settled && anim.playState === 'finished') resolveWith(anim, '_finished', anim);
                });
                events.push(function () {
                    if (anim._finished !== d && !syncNotify) return;
                    if (!d.settled) resolveWith(anim, '_finished', anim);
                    fire(anim, 'finish', anim.currentTime);
                });
                wake();
            }
        } else if (anim._finishedSeen || anim._finished.settled) {
            anim._finishedSeen = false;
            if (anim._finished.settled) anim._finished = deferred();
        }
    }
    function fire(anim, type, current) {
        var e = new global.Event(type);
        Object.defineProperty(e, 'currentTime', { value: current === undefined ? null : current, enumerable: true });
        Object.defineProperty(e, 'timelineTime', { value: timelineTime(anim), enumerable: true });
        anim.dispatchEvent(e);
    }
    /* A turn: what was pending starts or pauses. */
    function settlePending(anim) {
        var now = timelineTime(anim);
        if (now === null) return;
        if (anim._pendingPlay) {
            if (anim._pendingRate !== null) { anim._rate = anim._pendingRate; anim._pendingRate = null; }
            /* (a progress-based one's start: the start of its range, the end when reversed) */
            if (anim._autoAlign) {
                anim._autoAlign = false;
                anim._hold = anim._rate === 0 ? anim._hold : null;
                if (anim._rate !== 0) anim._start = anim._rate > 0 ? 0 : 100;
            }
            if (anim._hold !== null) {
                if (anim._rate !== 0) { anim._start = now - anim._hold / anim._rate; anim._hold = null; }
            } else if (anim._start !== null && anim._rate !== 0) {
                /* (the start time set by script stays) */
            }
            anim._pendingPlay = false;
        } else if (anim._pendingPause) {
            if (anim._start !== null && anim._hold === null) anim._hold = (now - anim._start) * anim._rate;
            if (anim._pendingRate !== null) { anim._rate = anim._pendingRate; anim._pendingRate = null; }
            anim._start = null;
            anim._pendingPause = false;
        } else {
            return;
        }
        if (!anim._ready.settled) resolveWith(anim, '_ready', anim);
        updateFinished(anim, false);
    }
    function silentlySetTime(anim, t) {
        if (t !== null) anim._autoAlign = false;
        if (t === null) {
            if (anim._start !== null || anim._hold !== null) throw new TypeError('Cannot set the current time to null');
            return;
        }
        var now = timelineTime(anim);
        if (anim._hold !== null || anim._start === null || now === null || anim._rate === 0) anim._hold = t;
        else anim._start = now - t / anim._rate;
        if (now === null) anim._start = null;
        anim._prevTime = null;
    }
    setAccessors(Animation.prototype, {
        effect: [function () { return this._effect; }, function (e) {
            if (e === this._effect) return;
            if (e !== null && !(e instanceof AnimationEffect)) throw new TypeError('Invalid effect');
            var was = this._effect;
            if (was && was._target) dirtyTargets.add(was._target);
            if (was) was._anim = null;
            this._effect = null;
            if (e) attachEffect(this, e);
            changed(this);
            updateFinished(this, false);
        }],
        timeline: [function () { return this._timeline; }, function (t) {
            if (t === this._timeline) return;
            /* (Web Animations 2 "set the timeline of an animation": to or from a progress-based timeline, the progress
             * carried across, a running one played again on the new one) */
            var prevState = this.playState, wasTime = currentOf(this), oldEnd = endOf(this);
            var prevProgress = wasTime !== null && oldEnd > 0 && isFinite(oldEnd) ? wasTime / oldEnd : null;
            var fromFinite = progressOf(this);
            this._timeline = t;
            var toFinite = progressOf(this), newEnd = endOf(this);
            if (toFinite) {
                this._autoAlign = true;
                this._start = null;
                this._hold = null;
                if (prevState === 'running' || prevState === 'finished') {
                    if (!this._pendingPlay) newReady(this);
                    this._pendingPlay = true;
                } else if (prevState === 'paused' && prevProgress !== null) this._hold = prevProgress * newEnd;
            } else if (fromFinite) {
                if (prevProgress !== null) {
                    if (this._start === null && this._hold === null) this._hold = 0;
                    silentlySetTime(this, prevProgress * newEnd);
                }
            } else if (wasTime !== null && this._start !== null) silentlySetTime(this, wasTime);
            updateFinished(this, false);
            changed(this);
        }],
        startTime: [function () { return timeOut(this, this._start); }, function (v) {
            v = timeIn(this, v);
            this._autoAlign = false;
            var now = timelineTime(this), was = currentOf(this);
            if (now === null && v !== null) this._hold = null;
            this._start = v;
            if (v !== null) this._hold = this._rate === 0 ? this._hold : null;
            else this._hold = was;
            var wasPending = pending(this);
            this._pendingPlay = this._pendingPause = false;
            if (this._pendingRate !== null) { this._rate = this._pendingRate; this._pendingRate = null; }
            if (wasPending && !this._ready.settled) resolveWith(this, '_ready', this);
            updateFinished(this, true);
            changed(this);
        }],
        currentTime: [function () { return timeOut(this, currentOf(this)); }, function (v) {
            v = timeIn(this, v);
            if (v !== null && !isFinite(v)) throw new TypeError('Invalid current time');
            silentlySetTime(this, v);
            if (this._pendingPause) {
                this._hold = v;
                if (this._pendingRate !== null) { this._rate = this._pendingRate; this._pendingRate = null; }
                this._start = null;
                this._pendingPause = false;
                if (!this._ready.settled) resolveWith(this, '_ready', this);
            }
            updateFinished(this, true);
            changed(this);
        }],
        playbackRate: [function () { return this._rate; }, function (v) {
            this._pendingRate = null;
            var was = currentOf(this);
            this._rate = Number(v);
            if (was !== null) silentlySetTime(this, was);
            updateFinished(this, was !== null);
            changed(this);
        }],
        playState: [function () {
            var cur = currentOf(this);
            if (cur === null && this._start === null && !pending(this)) return 'idle';
            if (this._pendingPause || (this._start === null && !this._pendingPlay)) return 'paused';
            var rate = this._pendingRate !== null ? this._pendingRate : this._rate;
            if (cur !== null && ((rate > 0 && cur >= endOf(this)) || (rate < 0 && cur <= 0))) return 'finished';
            return 'running';
        }, undefined],
        replaceState: [function () { return this._replace; }, undefined],
        pending: [function () { return pending(this); }, undefined],
        ready: [function () { return this._ready.promise; }, undefined],
        finished: [function () { return this._finished.promise; }, undefined]
    });
    function playAnimation(anim, autoRewind) {
        /* (a progress-based one: its start aligned with its range once the play is due) */
        if (progressOf(anim)) {
            var prate = anim._pendingRate !== null ? anim._pendingRate : anim._rate;
            if (anim._pendingPause) anim._pendingPause = false;
            if (prate !== 0 || currentOf(anim) === null) {
                anim._autoAlign = true;
                if (prate === 0 && anim._hold === null) anim._hold = 0;
                else if (prate !== 0) anim._hold = null;
                anim._start = null;
            }
            if (!anim._pendingPlay) newReady(anim);
            anim._pendingPlay = true;
            updateFinished(anim, false);
            changed(anim);
            return;
        }
        var cur = currentOf(anim), rate = anim._pendingRate !== null ? anim._pendingRate : anim._rate, seek = false, end = endOf(anim), abortPause = false;
        if (rate > 0 && autoRewind && (cur === null || cur < 0 || cur >= end)) { anim._hold = 0; seek = true; }
        else if (rate < 0 && autoRewind && (cur === null || cur <= 0 || cur > end)) {
            if (end === Infinity) throw new global.DOMException('Cannot play a reversed infinite animation', 'InvalidStateError');
            anim._hold = end;
            seek = true;
        } else if (rate === 0 && cur === null) { anim._hold = 0; seek = true; }
        if (anim._pendingPause) { anim._pendingPause = false; abortPause = true; }
        if (anim._pendingPlay && !seek) { /* (already on its way) */ }
        if (anim._hold === null && !abortPause && anim._pendingRate === null) {
            if (!anim._pendingPlay && anim._start !== null) { updateFinished(anim, false); changed(anim); return; }
        }
        if (anim._hold !== null) anim._start = null;
        if (!anim._pendingPlay) newReady(anim);
        anim._pendingPlay = true;
        updateFinished(anim, false);
        changed(anim);
    }
    setMethods(Animation.prototype, {
        play: function () { playAnimation(this, true); },
        pause: function () {
            if (this._pendingPause) return;
            var cur = currentOf(this);
            if (this._autoAlign && cur === null) { this._autoAlign = false; this._hold = (this._pendingRate !== null ? this._pendingRate : this._rate) < 0 ? endOf(this) : 0; }
            this._autoAlign = false;
            if (cur === null) {
                if (this._rate >= 0) this._hold = 0;
                else {
                    if (endOf(this) === Infinity) throw new global.DOMException('Cannot pause a reversed infinite animation', 'InvalidStateError');
                    this._hold = endOf(this);
                }
            }
            if (!this._pendingPlay) newReady(this);
            this._pendingPlay = false;
            this._pendingPause = true;
            updateFinished(this, false);
            changed(this);
        },
        finish: function () {
            var rate = this._pendingRate !== null ? this._pendingRate : this._rate;
            if (rate === 0) throw new global.DOMException('Cannot finish an animation with a playback rate of 0', 'InvalidStateError');
            var end = endOf(this);
            if (rate > 0 && end === Infinity) throw new global.DOMException('Cannot finish an infinite animation', 'InvalidStateError');
            if (this._pendingRate !== null) { this._rate = this._pendingRate; this._pendingRate = null; }
            var limit = rate < 0 ? 0 : end;
            silentlySetTime(this, limit);
            var now = timelineTime(this);
            if (this._start === null && now !== null) { this._start = now - limit / this._rate; this._hold = null; }
            var hadPending = pending(this);
            this._pendingPause = false;
            if (this._pendingPlay && this._start !== null) this._pendingPlay = false;
            if (hadPending && !pending(this) && !this._ready.settled) resolveWith(this, '_ready', this);
            /* (sync: the promise and event don't wait for a turn's check) */
            updateFinished(this, true, true);
            changed(this);
        },
        cancel: function () {
            var self = this;
            self._autoAlign = false;
            if (self.playState !== 'idle') {
                if (!self._ready.settled) {
                    self._ready.settled = true;
                    self._ready.reject(new global.DOMException('The animation was canceled', 'AbortError'));
                }
                self._ready = deferred();
                self._ready.settled = true;
                self._ready.resolve(self);
                self._pendingPlay = self._pendingPause = false;
                if (!self._finished.settled) {
                    self._finished.settled = true;
                    self._finished.reject(new global.DOMException('The animation was canceled', 'AbortError'));
                }
                self._finished = deferred();
                self._finishedSeen = false;
                events.push(function () { fire(self, 'cancel', null); });
                wake();
            }
            self._hold = null;
            self._start = null;
            self._prevTime = null;
            changed(self);
        },
        reverse: function () {
            if (timelineTime(this) === null) throw new global.DOMException('The animation has no active timeline', 'InvalidStateError');
            var was = this._pendingRate !== null ? this._pendingRate : this._rate;
            this._pendingRate = -was;
            try { playAnimation(this, true); }
            catch (e) { this._pendingRate = null; throw e; }
        },
        updatePlaybackRate: function (v) {
            this._pendingRate = Number(v);
            var state = this.playState;
            if (pending(this)) return;
            if (state === 'idle' || state === 'paused') {
                this._rate = this._pendingRate;
                this._pendingRate = null;
                return;
            }
            if (state === 'finished') {
                var now = timelineTime(this), cur = currentOf(this);
                if (this._pendingRate === 0) this._start = now;
                else if (now !== null) this._start = now - cur / this._pendingRate;
                this._rate = this._pendingRate;
                this._pendingRate = null;
                updateFinished(this, false);
                changed(this);
                return;
            }
            playAnimation(this, false);
        },
        persist: function () { this._replace = 'persisted'; },
        commitStyles: function () {
            var e = this._effect;
            if (!e || !e._target) return;
            if (e._pseudo) throw new global.DOMException('The target is a pseudo-element', 'NoModificationAllowedError');
            /* (a target with no style attribute: nothing to write to) */
            var st0 = e._target.style;
            if (!st0 || typeof st0.setProperty !== 'function') throw new global.DOMException('The target element has no style attribute.', 'NoModificationAllowedError');
            /* (one not being rendered: disconnected, or itself or an ancestor display:none) */
            if (!e._target.isConnected) throw new global.DOMException('The target element is not being rendered.', 'InvalidStateError');
            for (var an = e._target; an && an.nodeType === 1; an = an.parentElement || (an.parentNode && an.parentNode.host) || null) {
                var cd = '';
                try { cd = global.getComputedStyle(an).display; } catch (x) { }
                if (cd === 'none') throw new global.DOMException('The target element is not being rendered.', 'InvalidStateError');
            }
            var c = computedTiming(e);
            /* (outside its active interval: its value as though it filled both ways, as engines commit it) */
            if (c.progress === null && e._t) {
                var sf = e._t.fill;
                e._t.fill = 'both';
                try { c = computedTiming(e); } finally { e._t.fill = sf; }
            }
            if (c.progress === null) return;
            var values = new Map();
            tfCommitting = true;
            try { sampleEffect(e, c.progress, values, e._target); } finally { tfCommitting = false; }
            values.forEach(function (v, p) { e._target.style.setProperty(p, v); });
        }
    });

    /* ---- CSSAnimation, CSSTransition: Animation objects over css_anim.c's rows ---- */
    var rowOp = global.__cyberAnimRow, wrappers = new Map(), awaitingEnd = new Set();
    function rowTiming(a) {
        if (a._gone) return null;
        var v = rowOp(0, a._rec.row, a._rec.gen);
        if (v) { hide(a, '_lastV', v); hide(a, '_lastAt', global.performance.now()); }
        return v;
    }
    /* (the store's clock, on the timeline's) */
    function clockDelta(v) { return global.performance.now() - v[9]; }
    function CSSAnimation() { throw new TypeError('Illegal constructor'); }
    function CSSTransition() { throw new TypeError('Illegal constructor'); }
    CSSAnimation.prototype = Object.create(Animation.prototype, { constructor: { value: CSSAnimation, writable: true, configurable: true } });
    CSSTransition.prototype = Object.create(Animation.prototype, { constructor: { value: CSSTransition, writable: true, configurable: true } });
    Object.defineProperty(CSSAnimation.prototype, Symbol.toStringTag, { value: 'CSSAnimation', configurable: true });
    Object.defineProperty(CSSTransition.prototype, Symbol.toStringTag, { value: 'CSSTransition', configurable: true });
    /* (as Web IDL has them: interfaces of Animation, their prototypes fixed, the names on them) */
    [CSSAnimation, CSSTransition].forEach(function (C) {
        Object.setPrototypeOf(C, Animation);
        Object.defineProperty(C, 'prototype', { writable: false, enumerable: false, configurable: false });
    });
    Object.defineProperty(CSSTransition.prototype, 'transitionProperty', { configurable: true, enumerable: true, get: function () { if (!this || !Object.prototype.hasOwnProperty.call(this, '_tp')) throw new TypeError('Illegal invocation'); return this._tp; } });
    Object.defineProperty(CSSAnimation.prototype, 'animationName', { configurable: true, enumerable: true, get: function () { if (!this || !Object.prototype.hasOwnProperty.call(this, '_an')) throw new TypeError('Illegal invocation'); return this._an; } });
    /* (an event's animation: the wrapper of the row it is for) */
    hide(global, '__cyberAnimEventWrap', function (el, row, gen, trans, name, pseudo) {
        var rec = { row: row, gen: gen, pseudo: pseudo || '' };
        if (trans) rec.transitionProperty = name; else rec.animationName = name;
        return wrapRow(rec, el);
    });
    /* What's left once its row has gone. */
    function settleRow(a) {
        if (a._gone) return;
        var v = rowTiming(a);
        if (v) { if (v[6]) hide(a, '_ended', true); return; }
        a._gone = true;
        /* (gone after its end time, as last read: it ended; before: cancelled, by a change of style) */
        var lv = a._lastV;
        if (!a._ended && lv && !a._cancelled && lv[9] + (global.performance.now() - a._lastAt) >= lv[0] + lv[1] + lv[2] * lv[3] - 1) hide(a, '_ended', true);
        a._state = a._ended ? 'finished' : 'idle';
    }
    /* (what a script change to one of them does to style read next: the element marked changed) */
    function touchRow(a) {
        var t = a._cssEffect && a._cssEffect._target;
        if (t && !applying) { setStyle(t, '--cyber-seek: 1'); setStyle(t, null); applyTarget(t); }
    }
    [CSSAnimation.prototype, CSSTransition.prototype].forEach(function (P) {
        setAccessors(P, {
            effect: [function () { return this._cssEffect; }, function (v) {
                /* (no effect: finished at once, the style as it is after the change) */
                if (v === null) {
                    settleRow(this);
                    var tv = rowTiming(this);
                    if (tv) rowOp(1, this._rec.row, this._rec.gen, tv[1] + tv[2] * tv[3]);
                    touchRow(this);
                    hide(this, '_cssEffect', null);
                } else if (v instanceof KeyframeEffect) hide(this, '_cssEffect', v);
            }],
            timeline: [function () { return this._noTimeline ? null : this._sdTimeline !== undefined ? this._sdTimeline : defaultTimeline; }, function (v) {
                /* (no timeline: it stops running, cancelled) */
                if (v === null) { if (!this._gone) this.cancel(); hide(this, '_noTimeline', true); }
                else hide(this, '_noTimeline', false);
            }],
            pending: [function () { return false; }, undefined],
            ready: [function () { return Promise.resolve(this); }, undefined],
            finished: [function () {
                settleRow(this);
                if (this._gone) return this._state === 'idle' ? new Promise(noop) : Promise.resolve(this);
                awaitingEnd.add(this);
                wake();
                return this._finished.promise;
            }, undefined],
            playbackRate: [function () { return 1; }, noop],
            playState: [function () {
                settleRow(this);
                if (this._gone) return this._state;
                var v = rowTiming(this);
                if (v[5]) return 'paused';
                return v[6] ? 'finished' : 'running';
            }, undefined],
            currentTime: [function () {
                settleRow(this);
                if (this._gone) return this._state === 'idle' ? null : this._lastEnd;
                var v = rowTiming(this);
                this._lastEnd = v[1] + v[2] * v[3];
                return v[4];
            }, function (t) {
                settleRow(this);
                if ((t === null || t === undefined) && !this._gone) throw new TypeError('currentTime may not be changed from resolved to unresolved');
                if (this._gone || t === null || t === undefined) return;
                rowOp(1, this._rec.row, this._rec.gen, Number(t));
                touchRow(this);
            }],
            startTime: [function () {
                settleRow(this);
                var v = rowTiming(this);
                return v && !v[5] ? v[0] + clockDelta(v) : null;
            }, function (t) {
                settleRow(this);
                var v = rowTiming(this);
                if (v && t !== null && t !== undefined) { rowOp(2, this._rec.row, this._rec.gen, Number(t) - clockDelta(v)); touchRow(this); }
            }]
        });
        setMethods(P, {
            play: function () { settleRow(this); if (!this._gone) { rowOp(4, this._rec.row, this._rec.gen); touchRow(this); } },
            pause: function () { settleRow(this); if (!this._gone) { rowOp(3, this._rec.row, this._rec.gen); touchRow(this); } },
            cancel: function () {
                settleRow(this);
                if (!this._gone) { this._rec.cancel(); this._gone = true; hide(this, '_cancelled', true); touchRow(this); }
                this._state = 'idle';
                awaitingEnd.delete(this);
            },
            finish: function () {
                settleRow(this);
                var v = rowTiming(this);
                if (!v) return;
                if (!isFinite(v[3])) throw new global.DOMException('Cannot finish an infinite animation', 'InvalidStateError');
                rowOp(1, this._rec.row, this._rec.gen, v[1] + v[2] * v[3]);
                touchRow(this);
            },
            reverse: noop,
            updatePlaybackRate: noop,
            commitStyles: function () { if (!this._gone) this._rec.commitStyles(); }
        });
    });
    /* ---- scroll-driven CSS animations (Scroll-driven Animations 1): a CSS animation whose animation-timeline is
     * scroll(), view() or a named timeline goes by that timeline's progress, its time-based duration made the whole
     * of it; driven each frame, once any style has given an animation-timeline (css_parser.c) ---- */
    (function () {
        if (!global.document || typeof global.__cyberCssSawTimeline !== 'function') return;
        var doc = global.document, gcs = function (el, ps) { return global.getComputedStyle(el, ps || null); };
        var animEls = typeof global.__cyberAnimEls === 'function' ? global.__cyberAnimEls : null;
        /* (the top-level commas of a list) */
        var splitList = function (v) {
            var out = [], depth = 0, cur = '';
            String(v || '').split('').forEach(function (c) {
                if (c === '(') depth++;
                else if (c === ')') depth--;
                if (c === ',' && depth === 0) { out.push(cur.trim()); cur = ''; } else cur += c;
            });
            out.push(cur.trim());
            return out;
        };
        var scrollerFor = function (el, which) {
            if (which === 'root') return doc.scrollingElement || doc.documentElement;
            if (which === 'self') return el;
            for (var p = el.parentElement; p; p = p.parentElement) {
                if (p === doc.documentElement || p === doc.body) break;
                if (isScroller(p)) return p;
            }
            return doc.scrollingElement || doc.documentElement;
        };
        var cache = new WeakMap();
        var cached = function (el, key, make) {
            var m = cache.get(el);
            if (!m) { m = {}; cache.set(el, m); }
            if (!(key in m)) m[key] = make();
            return m[key];
        };
        /* (a named timeline: the nearest declaring element among the subject and its ancestors, or within an ancestor
         * whose timeline-scope names it) */
        var declares = function (p, name) {
            var cs = gcs(p);
            var sn = splitList(cs.scrollTimelineName), si = sn.indexOf(name);
            if (si >= 0) {
                var ax = splitList(cs.scrollTimelineAxis);
                return cached(p, 'S' + name + (ax[si] || ax[0] || 'block'), function () { return new ScrollTimeline({ source: p, axis: ax[si] || ax[0] || 'block' }); });
            }
            var vn = splitList(cs.viewTimelineName), vi = vn.indexOf(name);
            if (vi >= 0) {
                var vax = splitList(cs.viewTimelineAxis), vin = splitList(cs.viewTimelineInset);
                var axis = vax[vi] || vax[0] || 'block', inset = vin[vi] || vin[0] || 'auto';
                return cached(p, 'V' + name + axis + inset, function () { return new ViewTimeline({ subject: p, axis: axis, inset: inset }); });
            }
            return null;
        };
        var named = function (el, name) {
            for (var p = el; p; p = p.parentElement) {
                var d = declares(p, name);
                if (d) return d;
                var sc = splitList(gcs(p).timelineScope);
                if (sc.indexOf(name) >= 0 || sc.indexOf('all') >= 0) {
                    var all = p.querySelectorAll('*');
                    for (var i = 0; i < all.length; i++) { var dd = declares(all[i], name); if (dd) return dd; }
                    return null;
                }
            }
            return null;
        };
        var timelineOf = function (el, spec) {
            spec = String(spec || 'auto').trim();
            if (spec === 'auto') return undefined;
            if (spec === 'none') return null;
            var m = /^scroll\((.*)\)$/.exec(spec);
            if (m) {
                var w = m[1].trim().split(/\s+/).filter(Boolean), which = 'nearest', axis = 'block';
                w.forEach(function (x) { if (/^(nearest|root|self)$/.test(x)) which = x; else if (/^(block|inline|x|y)$/.test(x)) axis = x; });
                var src = scrollerFor(el, which);
                return cached(src, 'A' + axis + '|' + which + '|' + (which === 'self' ? '' : ''), function () { return new ScrollTimeline({ source: src, axis: axis }); });
            }
            m = /^view\((.*)\)$/.exec(spec);
            if (m) {
                var parts = m[1].trim().split(/\s+/).filter(Boolean), vaxis = 'block', ins = [];
                parts.forEach(function (x) { if (/^(block|inline|x|y)$/.test(x)) vaxis = x; else ins.push(x); });
                var inset = ins.length ? ins.join(' ') : 'auto';
                return cached(el, 'W' + vaxis + inset, function () { return new ViewTimeline({ subject: el, axis: vaxis, inset: inset }); });
            }
            if (/^--/.test(spec)) return named(el, spec);
            return undefined;
        };
        /* (a view timeline's named range at a percentage, as a scroll offset; a scroll timeline's offsets: of its range) */
        var rangeEdge = function (tl, v, isEnd) {
            v = String(v || 'normal').trim();
            var vt = tl instanceof ViewTimeline, g = vt ? tl._range() : null;
            var sc = tl._source || (vt ? null : null);
            var max = 0;
            if (vt) { if (!g) return null; max = g.max; }
            else {
                var src = tl._source;
                if (!src || !isScroller(src)) return null;
                var r = scrollRange(src, vertAxis(src, tl._axis));
                max = r.max;
            }
            var lenTo = function (s, base) {
                var mm = /^(-?[\d.]+)(px|%)$/.exec(s);
                if (!mm) return null;
                return mm[2] === '%' ? Number(mm[1]) / 100 * base : Number(mm[1]);
            };
            if (v === 'normal') return vt ? (isEnd ? g.end : g.start) : (isEnd ? max : 0);
            if (!vt) { var o = lenTo(v, max); return o === null ? (isEnd ? max : 0) : o; }
            var words = v.split(/\s+/), name = words[0], pctS = words[1];
            if (!/^(cover|contain|entry|exit|entry-crossing|exit-crossing)$/.test(name)) { var o2 = lenTo(v, g.end - g.start); return o2 === null ? null : g.start + o2; }
            var size = g.size, view = g.view;
            var lo, hi;
            switch (name) {
            case 'cover': lo = g.start; hi = g.end; break;
            case 'contain': lo = g.start + Math.min(size, view); hi = g.end - Math.min(size, view); if (hi < lo) { var t_ = lo; lo = hi; hi = t_; } break;
            case 'entry': lo = g.start; hi = g.start + Math.min(size, view); break;
            case 'exit': lo = g.end - Math.min(size, view); hi = g.end; break;
            case 'entry-crossing': lo = g.start; hi = g.start + size; break;
            case 'exit-crossing': lo = g.end - size; hi = g.end; break;
            }
            var frac = pctS === undefined ? (isEnd ? 1 : 0) : (/%$/.test(pctS) ? Number(pctS.slice(0, -1)) / 100 : null);
            if (frac === null) { var o3 = lenTo(pctS, 0); return o3 === null ? null : lo + o3; }
            return lo + (hi - lo) * frac;
        };
        var progress = function (tl, rs, re) {
            if (!tl) return null;
            var vt = tl instanceof ViewTimeline;
            var pos;
            if (vt) { var g = tl._range(); if (!g) return null; pos = g.pos; }
            else {
                var src = tl._source;
                if (!src || !src.isConnected || !isScroller(src)) return null;
                var r = scrollRange(src, vertAxis(src, tl._axis));
                if (!(r.max > 0)) return null;
                pos = r.pos;
            }
            var a = rangeEdge(tl, rs, false), b = rangeEdge(tl, re, true);
            if (a === null || b === null || !(b > a)) return null;
            /* (a range's ends exactly: floating point's last bits left out) */
            var prog_ = (pos - a) / (b - a);
            if (Math.abs(prog_ - Math.round(prog_)) < 1e-7) prog_ = Math.round(prog_);
            return prog_;
        };
        var drive = function () {
            if (!global.__cyberCssSawTimeline()) return;
            var list = [];
            /* (each element's CSS animations, the ended ones too: a duration-auto one ends at once, before it is driven) */
            try {
                var root = doc.documentElement;
                /* (the elements with CSS animations, as the engine has them; else every element's style) */
                var els = animEls ? animEls() : root ? [root].concat(Array.from(root.querySelectorAll('*'))) : [];
                var nat = global.Element && global.Element.prototype && global.__cyberRowsOf;
                els.forEach(function (el) {
                    if (!animEls && gcs(el).animationName === 'none') return;
                    var rows = nat ? nat.call(el, true) : [];
                    Array.from(rows).forEach(function (rec) { list.push(wrapRow(rec, el)); });
                });
            } catch (e) { return; }
            /* (only an element a rule setting a timeline may match, or one with it in its style attribute, can have one:
             * the others' styles aren't read, each a style query (and a layout, after a change) a frame; null: any) */
            var sels = global.__cyberTimelineSelectors ? global.__cyberTimelineSelectors() : null;
            var maySet = function (el) {
                if (!sels) return true;
                var st = el.getAttribute ? el.getAttribute('style') : null;
                if (st && /timeline/i.test(st)) return true;
                for (var i = 0; i < sels.length; i++) { try { if (el.matches(sels[i])) return true; } catch (e) { return true; } }
                return false;
            };
            list.forEach(function (a) {
                var eff = a._cssEffect || a._effect;
                if (!(a instanceof CSSAnimation) || a._gone || !eff) return;
                var el = eff._target;
                if (!el || !el.isConnected) return;
                if (a._sdTimeline === undefined && !maySet(el)) return;
                var cs = gcs(el, eff._pseudo);
                var names = splitList(cs.animationName), at = names.indexOf(a.animationName);
                if (at < 0) at = 0;
                var pick = function (prop) { var l = splitList(cs[prop]); return l[at % l.length]; };
                var tl = timelineOf(el, pick('animationTimeline'));
                if (tl === undefined) {
                    if (a._sdTimeline !== undefined) { hide(a, '_sdTimeline', undefined); rowOp(4, a._rec.row, a._rec.gen); touchRow(a); }
                    return;
                }
                hide(a, '_sdTimeline', tl);
                settleRow(a);
                var v = rowTiming(a);
                if (!v) return;
                if (!v[5]) rowOp(3, a._rec.row, a._rec.gen);
                /* (duration auto under a scroll timeline: the whole range, here a long fixed one) */
                if (v[2] === 0 && tl) { rowOp(5, a._rec.row, a._rec.gen, 100000); v = rowTiming(a) || v; }
                var p = tl ? progress(tl, pick('animationRangeStart'), pick('animationRangeEnd')) : null;
                var total = v[1] + v[2] * (isFinite(v[3]) ? v[3] : 1);
                /* (inactive: before its start, no effect unless it fills) */
                /* (outside the range: before or after the active interval, no effect without a fill; its end inclusive) */
                var t = p === null || p < 0 ? -1e9 : p > 1 ? total + 1e9 : p >= 1 ? total - 1e-6 : p * total;
                rowOp(1, a._rec.row, a._rec.gen, t);
                touchRow(a);
            });
        };
        var looping = false, nraf = null, lastTs = null;
        /* (each frame: driven once, the first time any frame callback of it runs) */
        var driveAt = function (ts) { if (ts !== lastTs) { lastTs = ts; try { drive(); } catch (e) { } } };
        /* (and again in its own callback: what the page changed in an earlier callback of the frame counts too) */
        var loop = function (ts) {
            lastTs = ts;
            try { drive(); } catch (e) { }
            nraf.call(global, loop);
        };
        var start = function () {
            if (looping || !global.__cyberCssSawTimeline()) return false;
            nraf = global.requestAnimationFrame;
            if (typeof nraf !== 'function') return false;
            looping = true;
            /* (the page's frame callbacks see this frame's scroll-driven values, "update animations" coming before "run
             * the animation frame callbacks") */
            var raf = function requestAnimationFrame(cb) {
                if (typeof cb !== 'function') return nraf.apply(this, arguments);
                return nraf.call(global, function (ts) { driveAt(ts); return cb.call(this, ts); });
            };
            try { Object.defineProperty(global, 'requestAnimationFrame', { configurable: true, writable: true, enumerable: true, value: raf }); } catch (e) { }
            nraf.call(global, loop);
            return true;
        };
        /* (started once a timeline was seen: anim_api.c asks at the first frame after) */
        Object.defineProperty(global, '__cyberScrollDrive', { configurable: true, value: function () { start(); } });
    })();
    var DIRECTIONS = ['normal', 'reverse', 'alternate', 'alternate-reverse'], FILLS = ['none', 'forwards', 'backwards', 'both'];
    function wrapRow(rec, el) {
        var key = rec.row + ':' + rec.gen, a = wrappers.get(key);
        if (a) return a;
        var isTransition = rec.transitionProperty !== undefined;
        a = Object.create(isTransition ? CSSTransition.prototype : CSSAnimation.prototype);
        hide(a, '_rec', rec);
        hide(a, '_gone', false);
        hide(a, '_state', 'finished');
        hide(a, '_lastEnd', 0);
        hide(a, '_finished', deferred());
        hide(a, '_rate', 1);
        hide(a, '_seq', ++sequence);
        hide(a, '_listeners', {});
        a.id = '';
        a.onfinish = a.oncancel = a.onremove = null;
        if (isTransition) hide(a, '_tp', rec.transitionProperty);
        else hide(a, '_an', rec.animationName);
        var effect = Object.create(KeyframeEffect.prototype);
        hide(effect, '_target', el);
        hide(effect, '_pseudo', rec.pseudo || null);
        hide(effect, '_composite', 'replace');
        hide(effect, '_frames', []);
        hide(effect, '_values', null);
        hide(effect, '_anim', a);
        var kept = timingOf(undefined);
        Object.defineProperty(effect, '_t', { configurable: true, get: function () {
            var v = rowTiming(a);
            if (!v) return kept;
            kept = timingOf({ delay: v[1], duration: v[2], iterations: v[3] });
            kept.fill = FILLS[v[7]] || 'none';
            kept.direction = DIRECTIONS[v[8]] || 'normal';
            /* (a transition's effect: filling backwards, eased by its transition-timing-function) */
            if (isTransition) {
                kept.fill = 'backwards';
                try {
                    var tcs = global.getComputedStyle(el), tn = String(tcs.transitionProperty).split(',').map(function (x) { return x.trim(); });
                    var ti = transitionItem(tn, rec.transitionProperty, sizeLogical(el, rec.transitionProperty));
                    if (ti >= 0) { var pe = parseEasing(listItem(tcs.transitionTimingFunction, ti)); kept.easing = pe.text; kept.fn = pe.fn; }
                } catch (e) { /* (as it was) */ }
            }
            return kept;
        }, set: function (t) {
            /* (updateTiming: what changed, to the engine's row) */
            var was = kept;
            kept = t;
            if (!t || a._gone || isTransition) return;
            if (typeof t.duration === 'number' && t.duration !== was.duration) rowOp(5, rec.row, rec.gen, t.duration);
            if (typeof t.delay === 'number' && t.delay !== was.delay) rowOp(6, rec.row, rec.gen, t.delay);
            if (typeof t.iterations === 'number' && t.iterations !== was.iterations) rowOp(7, rec.row, rec.gen, t.iterations);
        } });
        hide(a, '_cssEffect', effect);
        wrappers.set(key, a);
        return a;
    }

    /* "remove replaced animations" (Web Animations 4.5.x): a finished, filling animation whose every property later
     * replaceable animations of its target animate too goes out of the effect stack, with a remove event */
    function propsOfEffect(e) {
        var props = {};
        (e._frames || []).forEach(function (f) { Object.keys(frameLonghands(f)).forEach(function (p) { props[p] = true; }); });
        return Object.keys(props);
    }
    function replaceable(a) {
        if (a._replace !== 'active' || a._cssEffect || !a._effect || !a._effect._target) return false;
        if (!a._timeline || a._timeline._progress) return false;
        if (a.playState !== 'finished') return false;
        var c = computedTiming(a._effect);
        return c.progress !== null;
    }
    function removeReplaced() {
        var byT = new Map(), any = false;
        animations.forEach(function (a) {
            var e = a._effect;
            if (!e || !e._target || a._replace !== 'active') return;
            var key = e._target, l = byT.get(key);
            if (!l) byT.set(key, l = []);
            l.push(a);
            if (l.length > 1) any = true;
        });
        if (!any) return;
        byT.forEach(function (list, target) {
            if (list.length < 2) return;
            list.sort(function (x, y) { return x._seq - y._seq; });
            var covered = {};
            for (var i = list.length - 1; i >= 0; i--) {
                var a = list[i], rp = replaceable(a), props = propsOfEffect(a._effect);
                if (rp && i < list.length - 1 && props.length && props.every(function (p) { return covered[(a._effect._pseudo || '') + '|' + p]; })) {
                    a._replace = 'removed';
                    dirtyTargets.add(target);
                    (function (an) { events.push(function () { fire(an, 'remove', an.currentTime); }); })(a);
                    continue;
                }
                if (rp) props.forEach(function (p) { covered[(a._effect._pseudo || '') + '|' + p] = true; });
            }
        });
    }
    /* The event loop's turn (browser/anim_api.c): true while something still runs. */
    function settleEnds() {
        awaitingEnd.forEach(function (a) {
            var state = a.playState;
            if (state === 'finished') {
                awaitingEnd.delete(a);
                if (!a._finished.settled) resolveWith(a, '_finished', a);
            } else if (state === 'idle') {
                awaitingEnd.delete(a);
                /* (cancelled: what waited for its end hears so) */
                if (!a._finished.settled) {
                    a._finished.settled = true;
                    a._finished.reject(new global.DOMException('The animation was canceled', 'AbortError'));
                    a._finished = deferred();
                }
            }
        });
    }
    Object.defineProperty(global, '__cyberWebAnimTick', { configurable: true, value: function () {
        settleEnds();
        running.forEach(function (a) { settlePending(a); });
        running.forEach(function (a) {
            if (a.playState === 'running' || a.playState === 'finished') {
                updateFinished(a, false);
                if (a._effect && a._effect._target) dirtyTargets.add(a._effect._target);
            }
            if (!pending(a) && a.playState !== 'running') running.delete(a);
        });
        progressLinked.forEach(function (a) {
            if (a.playState === 'idle' || !a._timeline || !a._timeline._progress) { progressLinked.delete(a); return; }
            var p = null;
            try { p = typeof a._timeline._pct === 'function' ? a._timeline._pct() : null; } catch (e) { p = null; }
            if (p === a._lastPct) return;
            a._lastPct = p;
            updateFinished(a, false);
            if (a._effect && a._effect._target) dirtyTargets.add(a._effect._target);
        });
        /* (removing replaced animations changed YouTube's replay: nodes 3228, calls +14%; off until it is checked against a browser) */
        /* (what finished in this update: its finished promise resolved in this update's microtask checkpoint) */
        settleEnds();
        parkDormant();
        removeReplaced();
        inTick++;
        try { applyDirty(); } finally { inTick--; }
        return running.size > 0 || events.length > 0 || awaitingEnd.size > 0 || progressLinked.size > 0;
    } });
    /* (the update's rest, after its microtask checkpoint (anim_api.c): the events due dispatched, replaced animations
     * removed before it, Web Animations "update animations and send events" steps 4-5) */
    Object.defineProperty(global, '__cyberWebAnimTick2', { configurable: true, value: function () {
        var due = events;
        events = [];
        due.forEach(function (f) { try { f(); } catch (e) { global.setTimeout(function () { throw e; }, 0); } });
        return events.length > 0;
    } });

    /* (animation-range values: a timeline range name (not none) and a length-percentage without font-relative units,
     * as a string, a TimelineRangeOffset or a CSSNumericValue; anything else a TypeError, Scroll-driven Animations 4.1) */
    var FONT_REL = /[\d.](r?em|r?ex|r?cap|r?ch|r?ic|r?lh)(?![a-z])/i;
    function checkRange(v) {
        if (v === undefined || v === null) return;
        var bad = function () { throw new TypeError('Invalid animation range'); };
        var offStr = function (o) { if (o === undefined || o === null) return; if (FONT_REL.test(String(o))) bad(); };
        if (typeof v === 'string') {
            var t = v.trim();
            if (/^none(\s|$)/i.test(t)) bad();
            if (FONT_REL.test(t)) bad();
            return;
        }
        if (typeof v === 'object') {
            if (global.CSSNumericValue && v instanceof global.CSSNumericValue) { offStr(v); return; }
            if (v.rangeName !== undefined) {
                var n = String(v.rangeName);
                if (!/^(cover|contain|entry|exit|entry-crossing|exit-crossing|scroll)$/.test(n)) bad();
            }
            offStr(v.offset);
        }
    }
    /* ---- Element.animate, getAnimations ---- */
    Object.defineProperty(ELP, 'animate', { configurable: true, enumerable: true, writable: true, value: function animate(keyframes, options) {
        /* (a view transition's pseudo-element: the element painting it, while there is one) */
        if (options && typeof options === 'object' && options.pseudoElement && global.__cyberVtEl) {
            var vte = global.__cyberVtEl(options.pseudoElement);
            if (vte) {
                var o2 = {};
                for (var ok in options) if (ok !== 'pseudoElement') o2[ok] = options[ok];
                var va = animate.call(vte, keyframes, o2);
                if (global.__cyberVtHold) global.__cyberVtHold(va);
                return va;
            }
        }
        if (options && typeof options === 'object') { checkRange(options.rangeStart); checkRange(options.rangeEnd); }
        var effect = new KeyframeEffect(this, keyframes, options);
        var anim = new Animation(effect, options && options.timeline !== undefined ? options.timeline : undefined);
        if (options && typeof options === 'object' && options.id !== undefined) anim.id = String(options.id);
        anim.play();
        return anim;
    } });
    function relevant(anim) {
        var e = anim._effect;
        if (!e) return false;
        var c = computedTiming(e);
        if (c.phase === 'idle') return false;
        var state = anim.playState;
        /* current: before or running; in effect: it gives a value */
        return c.phase === 'before' || c.phase === 'active' || (state !== 'finished' && c.phase === 'active') || c.progress !== null;
    }
    var rowsOf = ELP.getAnimations;
    if (rowsOf) Object.defineProperty(global, '__cyberRowsOf', { configurable: true, value: rowsOf });
    function nativeGetOf(el) {
        /* (style is up to date first: that's what starts them; a custom property's, by reading it) */
        if (el.isConnected) {
            var gcs = global.getComputedStyle(el);
            gcs.getPropertyValue('opacity');
            var tp = String(gcs.transitionProperty || '');
            if (tp.indexOf('--') >= 0) tp.split(',').forEach(function (n) { n = n.trim(); if (n.slice(0, 2) === '--') gcs.getPropertyValue(n); });
        }
        var got = Array.from(rowsOf.call(el)).map(function (rec) { var w = wrapRow(rec, el); rowTiming(w); return w; });
        /* (transitions started together: by property name) */
        got.sort(function (x, y) {
            if (x._tp === undefined || y._tp === undefined || !x._lastV || !y._lastV || Math.abs(x._lastV[0] - y._lastV[0]) > 0.5) return 0;
            return x._tp < y._tp ? -1 : x._tp > y._tp ? 1 : 0;
        });
        var st = transitionsOf.get(el), mine = {};
        if (st) st.forEach(function (rec, prop) { if (rec.run && !rec.run.over && !rec.run.quiet) { got.push(transitionAnimation(el, prop, rec.run)); mine[prop] = true; } });
        /* (one the script runs: not the engine's of the same property too) */
        return got.filter(function (x) { return !(x._rec && x._tp !== undefined && mine[x._tp]); });
    }
    var nativeGet = rowsOf ? { call: nativeGetOf_ } : null;
    function nativeGetOf_(el) { return nativeGetOf(el); }
    Object.defineProperty(ELP, 'getAnimations', { configurable: true, enumerable: true, writable: true, value: function getAnimations(options) {
        var el = this, out = nativeGet ? Array.from(nativeGet.call(el)) : [], mine = [];
        var subtree = !!(options && options.subtree);
        animations.forEach(function (a) {
            var t = a._effect && a._effect._target;
            if (t && (t === el || (subtree && el.contains(t))) && relevant(a)) mine.push(a);
        });
        if (subtree) {
            var kids = el.querySelectorAll('*');
            for (var i = 0; nativeGet && i < kids.length; i++) out = out.concat(Array.from(nativeGet.call(kids[i])));
        }
        mine.sort(function (x, y) { return x._seq - y._seq; });
        return out.concat(mine);
    } });
    var DP = global.Document && global.Document.prototype;
    if (DP) {
        Object.defineProperty(DP, 'timeline', { configurable: true, enumerable: true, get: function () { return defaultTimeline; } });
        Object.defineProperty(DP, 'getAnimations', { configurable: true, enumerable: true, writable: true, value: function getAnimations() {
            var root = this.documentElement;
            return root ? [root].concat(Array.from(root.querySelectorAll('*'))).reduce(function (all, el) {
                return nativeGet ? all.concat(Array.from(nativeGet.call(el))) : all;
            }, []).concat(Array.from(animations).filter(relevant).sort(function (x, y) { return x._seq - y._seq; }))
              .concat(typeof global.__cyberVtFades === 'function' ? global.__cyberVtFades() : []) : [];
        } });
    }
    var SRP = global.ShadowRoot && global.ShadowRoot.prototype;
    if (SRP) Object.defineProperty(SRP, 'getAnimations', { configurable: true, enumerable: true, writable: true, value: function getAnimations() {
        var root = this;
        return Array.from(animations).filter(function (a) {
            var t = a._effect && a._effect._target;
            return t && relevant(a) && t.getRootNode() === root;
        });
    } });

    /* (AnimationPlaybackEvent: an Event subclass, its times kept per event) */
    var APE = new WeakMap();
    var AnimationPlaybackEvent = class AnimationPlaybackEvent extends global.Event {
        constructor(type, init) {
            if (arguments.length < 1) throw new TypeError("Failed to construct 'AnimationPlaybackEvent': 1 argument required, but only 0 present.");
            super(type, init);
            var num = function (v) { if (v === undefined || v === null) return null; var n = Number(v); if (!isFinite(n)) throw new TypeError('The provided double value is non-finite.'); return n; };
            APE.set(this, { currentTime: num(init && init.currentTime), timelineTime: num(init && init.timelineTime) });
        }
        get currentTime() { var d = APE.get(this); if (!d) throw new TypeError('Illegal invocation'); return d.currentTime; }
        get timelineTime() { var d = APE.get(this); if (!d) throw new TypeError('Illegal invocation'); return d.timelineTime; }
    };
    Object.defineProperty(AnimationPlaybackEvent, 'length', { value: 1 });
    ['currentTime', 'timelineTime'].forEach(function (k) {
        var d = Object.getOwnPropertyDescriptor(AnimationPlaybackEvent.prototype, k);
        d.enumerable = true;
        Object.defineProperty(AnimationPlaybackEvent.prototype, k, d);
    });
    Object.defineProperty(AnimationPlaybackEvent.prototype, Symbol.toStringTag, { value: 'AnimationPlaybackEvent', configurable: true });

    /* (Web IDL: Animation's id and event handlers attributes of its prototype; each interface's members check what
     * they are called on, its operations their required arguments) */
    (function () {
        var AP = Animation.prototype;
        ['id', 'onfinish', 'oncancel', 'onremove'].forEach(function (k) {
            var slot = '_' + k + '_v';
            var g = { [k]: function () { if (!(this instanceof Animation)) throw new TypeError('Illegal invocation'); return this[slot] === undefined ? (k === 'id' ? '' : null) : this[slot]; } }[k];
            var st = { [k]: function (v) {
                if (!(this instanceof Animation)) throw new TypeError('Illegal invocation');
                hide(this, slot, k === 'id' ? String(v) : (typeof v === 'function' || (v !== null && typeof v === 'object') ? v : null));
            } }[k];
            Object.defineProperty(g, 'name', { value: 'get ' + k });
            Object.defineProperty(st, 'name', { value: 'set ' + k });
            Object.defineProperty(AP, k, { get: g, set: st, enumerable: true, configurable: true });
        });
        var guard = function (C, names) {
            var P = C.prototype;
            Object.getOwnPropertyNames(P).forEach(function (n) {
                if (n === 'constructor' || n.charAt(0) === '_' || (names && names.indexOf(n) < 0)) return;
                var d = Object.getOwnPropertyDescriptor(P, n);
                if (!d || !d.configurable) return;
                var chk = function (self) { if (!(self instanceof C)) throw new TypeError('Illegal invocation'); };
                if (d.get || d.set) {
                    var og = d.get, os = d.set;
                    if (og) { d.get = { [n]: function () { chk(this); return og.call(this); } }[n]; Object.defineProperty(d.get, 'name', { value: 'get ' + n }); }
                    if (os) { d.set = { [n]: function (v) { chk(this); return os.call(this, v); } }[n]; Object.defineProperty(d.set, 'name', { value: 'set ' + n }); }
                    Object.defineProperty(P, n, d);
                } else if (typeof d.value === 'function' && n !== 'id') {
                    var of = d.value, len = of.length;
                    var req = { updatePlaybackRate: 1, setKeyframes: 1 }[n] || 0;
                    var w = { [n]: function () {
                        if (!(this instanceof C)) throw new TypeError('Illegal invocation');
                        if (arguments.length < req) throw new TypeError("Failed to execute '" + n + "': " + req + ' argument required, but only ' + arguments.length + ' present.');
                        return of.apply(this, arguments);
                    } }[n];
                    Object.defineProperty(w, 'length', { value: req || len });
                    d.value = w;
                    Object.defineProperty(P, n, d);
                }
            });
        };
        guard(Animation, null);
        guard(AnimationEffect, null);
        guard(KeyframeEffect, null);
        guard(AnimationTimeline, ['currentTime', 'duration']);
    })();
    /* ---- Web Animations 2's members the idl has: timeline.play, a trigger, overallProgress, group effects' links
     * (an effect in no group: none), iterationComposite; the promise attributes reject for a wrong this; brand checks ---- */
    (function () {
        var bad = function () { return new TypeError('Illegal invocation'); };
        var defM = function (P, k, f, len) {
            Object.defineProperty(f, 'name', { value: k });
            Object.defineProperty(f, 'length', { value: len });
            Object.defineProperty(P, k, { value: f, writable: true, enumerable: true, configurable: true });
        };
        var defG = function (P, k, g, s) {
            Object.defineProperty(g, 'name', { value: 'get ' + k });
            if (s) Object.defineProperty(s, 'name', { value: 'set ' + k });
            Object.defineProperty(P, k, { get: g, set: s, enumerable: true, configurable: true });
        };
        var AP = Animation.prototype, EP = AnimationEffect.prototype, KP = KeyframeEffect.prototype;
        /* (TimelineTrigger(ranges): one range of a timeline (the document's by default), its activation and active
         * ranges, each copied from the other when only one is given; more than one timeline not supported) */
        if (typeof global.TimelineTrigger !== 'function') {
            var TTR = new WeakMap();
            var TT = function TimelineTrigger(list) {
                if (!new.target) throw new TypeError("Failed to construct 'TimelineTrigger': Please use the 'new' operator, this DOM object constructor cannot be called as a function.");
                var arr = [];
                if (list !== undefined && list !== null) {
                    if (typeof list !== 'object' || typeof list[Symbol.iterator] !== 'function') throw new TypeError("Failed to construct 'TimelineTrigger': The provided value cannot be converted to a sequence.");
                    arr = Array.from(list);
                }
                if (arr.length > 1) throw new TypeError("Failed to construct 'TimelineTrigger': More than one timeline is not supported.");
                var txt = function (v) { return v === undefined ? undefined : String(v); };
                var ranges = arr.map(function (o) {
                    o = o === undefined || o === null ? {} : o;
                    var tl = o.timeline === undefined || o.timeline === null ? global.document.timeline : o.timeline;
                    var as = txt(o.activationRangeStart), ae = txt(o.activationRangeEnd), xs = txt(o.activeRangeStart), xe = txt(o.activeRangeEnd);
                    var r = {
                        timeline: tl,
                        activationRangeStart: as !== undefined ? as : xs !== undefined ? xs : 'normal',
                        activationRangeEnd: ae !== undefined ? ae : xe !== undefined ? xe : 'normal',
                        activeRangeStart: xs !== undefined ? xs : as !== undefined ? as : 'auto',
                        activeRangeEnd: xe !== undefined ? xe : ae !== undefined ? ae : 'auto'
                    };
                    return Object.freeze(r);
                });
                var self = Object.create(new.target.prototype);
                TTR.set(self, Object.freeze(ranges));
                return self;
            };
            var ATp = global.AnimationTrigger && global.AnimationTrigger.prototype;
            TT.prototype = Object.create(ATp || Object.prototype, { constructor: { value: TT, writable: true, configurable: true } });
            if (global.AnimationTrigger) Object.setPrototypeOf(TT, global.AnimationTrigger);
            Object.defineProperty(TT.prototype, Symbol.toStringTag, { value: 'TimelineTrigger', configurable: true });
            defG(TT.prototype, 'ranges', function () { if (!TTR.has(this)) throw bad(); return TTR.get(this); });
            Object.defineProperty(global, 'TimelineTrigger', { value: TT, writable: true, configurable: true });
        }
        /* (SVG 2's ShadowAnimation: an animation of the source's effect on another target (a <use> instance's), on the
         * same timeline) */
        if (typeof global.ShadowAnimation !== 'function' && typeof global.Element === 'function') {
            var SHSRC = new WeakMap();
            var ShA = function ShadowAnimation(source, newTarget) {
                if (!new.target) throw new TypeError("Failed to construct 'ShadowAnimation': Please use the 'new' operator, this DOM object constructor cannot be called as a function.");
                if (arguments.length < 2) throw new TypeError("Failed to construct 'ShadowAnimation': 2 arguments required, but only " + arguments.length + ' present.');
                if (!(source instanceof Animation)) throw new TypeError("Failed to construct 'ShadowAnimation': parameter 1 is not of type 'Animation'.");
                var PE = global.CSSPseudoElement;
                if (!(newTarget instanceof global.Element) && !(typeof PE === 'function' && newTarget instanceof PE)) throw new TypeError("Failed to construct 'ShadowAnimation': parameter 2 is not of type '(Element or CSSPseudoElement)'.");
                var eff = null;
                if (source.effect instanceof KeyframeEffect) {
                    eff = new KeyframeEffect(source.effect);
                    if (newTarget instanceof global.Element) eff.target = newTarget;
                }
                var self = Reflect.construct(Animation, [eff, source.timeline], new.target);
                SHSRC.set(self, source);
                return self;
            };
            ShA.prototype = Object.create(Animation.prototype, { constructor: { value: ShA, writable: true, configurable: true } });
            Object.setPrototypeOf(ShA, Animation);
            Object.defineProperty(ShA, 'length', { value: 2 });
            Object.defineProperty(ShA.prototype, Symbol.toStringTag, { value: 'ShadowAnimation', configurable: true });
            defG(ShA.prototype, 'sourceAnimation', function () { if (!SHSRC.has(this)) throw bad(); return SHSRC.get(this); });
            Object.defineProperty(global, 'ShadowAnimation', { value: ShA, writable: true, configurable: true });
        }
        if (!('play' in AnimationTimeline.prototype)) defM(AnimationTimeline.prototype, 'play', function (effect) {
            if (!(this instanceof AnimationTimeline)) throw bad();
            var a = new Animation(effect === undefined ? null : effect, this);
            a.play();
            return a;
        }, 0);
        if (!('trigger' in AP)) {
            var trig = new WeakMap();
            defG(AP, 'trigger', function () { if (!(this instanceof Animation)) throw bad(); return trig.has(this) ? trig.get(this) : null; },
                 function (v) { if (!(this instanceof Animation)) throw bad(); trig.set(this, v === undefined ? null : v); });
        }
        if (!('overallProgress' in AP)) defG(AP, 'overallProgress', function () {
            if (!(this instanceof Animation)) throw bad();
            var e = this.effect, ct = this.currentTime;
            if (!e || ct === null || typeof ct !== 'number') return null;
            var end = e.getComputedTiming().endTime;
            if (!(end > 0)) return ct < 0 ? 0 : 1;
            return Math.min(1, Math.max(0, ct / end));
        });
        ['parent', 'previousSibling', 'nextSibling'].forEach(function (k) {
            if (!(k in EP)) defG(EP, k, function () { if (!(this instanceof AnimationEffect)) throw bad(); return null; });
        });
        ['before', 'after', 'replace'].forEach(function (k) {
            if (!(k in EP)) defM(EP, k, function () { if (!(this instanceof AnimationEffect)) throw bad(); }, 0);
        });
        if (!('remove' in EP)) defM(EP, 'remove', function () { if (!(this instanceof AnimationEffect)) throw bad(); }, 0);
        if (!('iterationComposite' in KP)) {
            var ic = new WeakMap();
            defG(KP, 'iterationComposite', function () { if (!(this instanceof KeyframeEffect)) throw bad(); return ic.get(this) || this._iterComposite || 'replace'; },
                 function (v) { if (!(this instanceof KeyframeEffect)) throw bad(); v = String(v); if (v === 'replace' || v === 'accumulate') { ic.set(this, v); Object.defineProperty(this, '_iterComposite', { value: v, configurable: true, writable: true }); } });
        }
        ['ready', 'finished'].forEach(function (k) {
            var d = Object.getOwnPropertyDescriptor(AP, k);
            if (!d || !d.get) return;
            var g0 = d.get;
            defG(AP, k, function () { if (!(this instanceof Animation)) return Promise.reject(bad()); return g0.call(this); });
        });
        var brand = function (P, k, C) {
            var f = P && P[k];
            if (typeof f !== 'function' || !C) return;
            var w = function () { if (!(this instanceof C)) throw bad(); return f.apply(this, arguments); };
            defM(P, k, w, f.length);
        };
        brand(global.Document && global.Document.prototype, 'getAnimations', global.Document);
        brand(global.ShadowRoot && global.ShadowRoot.prototype, 'getAnimations', global.ShadowRoot);
        brand(global.Element && global.Element.prototype, 'getAnimations', global.Element);
        brand(global.Element && global.Element.prototype, 'animate', global.Element);
    })();
    expose('AnimationEffect', AnimationEffect);
    expose('KeyframeEffect', KeyframeEffect);
    expose('AnimationTimeline', AnimationTimeline);
    expose('DocumentTimeline', DocumentTimeline);
    expose('ScrollTimeline', ScrollTimeline);
    expose('ViewTimeline', ViewTimeline);
    expose('Animation', Animation);
    expose('CSSAnimation', CSSAnimation);
    expose('CSSTransition', CSSTransition);
    expose('AnimationPlaybackEvent', AnimationPlaybackEvent);
})
