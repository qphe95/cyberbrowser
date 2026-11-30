/*
 * svg_dom.js - SVG 2's basic data types and their reflection (SVG 2 chapter 4,
 * "Basic Data Types and Interfaces"): SVGNumber, SVGLength, SVGAngle,
 * SVGPreserveAspectRatio, SVGNumberList, SVGLengthList, SVGStringList, the
 * SVGAnimated* interfaces, the elements' attributes reflected through them
 * (each baseVal live on its attribute, animVal the same values read only),
 * and SVGSVGElement's factory methods.  Installed in each window realm by
 * platform_api_install (browser/platform_api.c), as fn(global, window).
 */
(function (global, win) {
'use strict';
if (!global.document || typeof global.SVGElement !== 'function') return;
var DE = global.DOMException;
function TE(m) { return new TypeError(m); }
function noMod() { return new DE('The object is read-only.', 'NoModificationAllowedError'); }
function finite(v, what) {
    var n = Number(v);
    if (!isFinite(n)) throw TE("Failed to set '" + what + "': The provided float value is non-finite.");
    return n;
}
function fmt(n) { return String(Math.fround(n) === n ? n : +n.toPrecision(7)); }
function define(o, k, v) { Object.defineProperty(o, k, { value: v, writable: true, enumerable: true, configurable: true }); }
function getter(o, k, g, s) {
    Object.defineProperty(o, k, { enumerable: true, configurable: true, get: Object.defineProperty(g, 'name', { value: 'get ' + k }),
        set: s ? Object.defineProperty(s, 'name', { value: 'set ' + k }) : undefined });
}
function iface(name, C, parent) {
    if (parent) { C.prototype = Object.create(parent.prototype); Object.setPrototypeOf(C, parent); }
    Object.defineProperty(C, 'name', { value: name });
    Object.defineProperty(C.prototype, 'constructor', { value: C, writable: true, configurable: true });
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
    Object.defineProperty(C, 'prototype', { writable: false });
    Object.defineProperty(global, name, { value: C, writable: true, configurable: true, enumerable: false });
    return C;
}
function illegal(name) { return function () { throw TE("Failed to construct '" + name + "': Illegal constructor"); }; }
var S = new WeakMap();
function st(o) { var s = S.get(o); if (!s) throw TE('Illegal invocation'); return s; }
function make(C, s) { var o = Object.create(C.prototype); S.set(o, s); return o; }

/* ---- the attribute behind a value: read, written ---- */
function attrSource(el, attr) {
    return { el: el, attr: attr,
             get: function () { return el.getAttribute(attr); },
             set: function (v) { el.setAttribute(attr, v); } };
}
/* (animVal: what SMIL animation gives the attribute now, smil.js __cyberSmilVals (element -> { attribute: value }); else
 * the attribute) */
var SMILV = new WeakMap();
Object.defineProperty(global, '__cyberSmilVals', { value: SMILV, configurable: true });
function animGet(el, attr) {
    var m = SMILV.get(el);
    return m && Object.prototype.hasOwnProperty.call(m, attr) ? m[attr] : el.getAttribute(attr);
}
function animSource(el, attr) {
    return { el: el, attr: attr, get: function () { return animGet(el, attr); }, set: function () { throw noMod(); } };
}

/* ================================================================ SVGNumber */
var SVGNumber = iface('SVGNumber', illegal('SVGNumber'));
/* (s: { num, ro, owner: list or source, idx }) */
function numberOf(s) { if (s.read) s.read(); return s.num; }
getter(SVGNumber.prototype, 'value', function () { return numberOf(st(this)); }, function (v) {
    var s = st(this);
    if (s.ro) throw noMod();
    s.num = finite(v, 'value');
    if (s.write) s.write();
});

/* ================================================================ SVGLength */
var LEN_UNITS = ['', '', '%', 'em', 'ex', 'px', 'cm', 'mm', 'in', 'pt', 'pc'];
var LEN_RE = /^([+-]?(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?)(px|cm|mm|in|pt|pc|em|ex|%|vw|vh|vmin|vmax|vi|vb|rem|rex|ch|rch|ic|ric|lh|rlh|cap|rcap|q)?$/i;
/* (a CSS length unit SVGLength has no type for: SVG_LENGTHTYPE_UNKNOWN, the unit kept as css) */
function parseLength(str) {
    var m = LEN_RE.exec(String(str).trim());
    if (!m) return null;
    var u = m[2] ? m[2].toLowerCase() : '';
    var i = u === '' ? 1 : LEN_UNITS.indexOf(u);
    return i > 0 ? { num: Number(m[1]), unit: i } : { num: Number(m[1]), unit: 0, css: u };
}
function serializeLength(num, unit, css) { return fmt(num) + (unit === 1 ? '' : unit === 0 ? (css || '') : LEN_UNITS[unit]); }
/* (one of a unit in px for an element: a hidden probe with its font, 100 of the unit wide) */
function unitProbe(el, u) {
    var d = el && el.ownerDocument, b = d && (d.body || d.documentElement);
    if (!b || !el.isConnected) return null;
    var p = d.createElement('div'), cs = null;
    try { cs = global.getComputedStyle(el); } catch (e) { }
    var st_ = p.style;
    st_.position = 'absolute'; st_.visibility = 'hidden'; st_.height = '0'; st_.padding = '0'; st_.border = '0';
    if (cs) { st_.fontFamily = cs.fontFamily; st_.fontSize = cs.fontSize; st_.fontStyle = cs.fontStyle; st_.fontWeight = cs.fontWeight; st_.lineHeight = cs.lineHeight; st_.writingMode = cs.writingMode; st_.textOrientation = cs.textOrientation; }
    st_.width = '100' + u;
    b.appendChild(p);
    var w = p.getBoundingClientRect().width;
    p.remove();
    return isFinite(w) ? w / 100 : null;
}
var SVGLength = iface('SVGLength', illegal('SVGLength'));
['SVG_LENGTHTYPE_UNKNOWN', 'SVG_LENGTHTYPE_NUMBER', 'SVG_LENGTHTYPE_PERCENTAGE', 'SVG_LENGTHTYPE_EMS', 'SVG_LENGTHTYPE_EXS', 'SVG_LENGTHTYPE_PX',
 'SVG_LENGTHTYPE_CM', 'SVG_LENGTHTYPE_MM', 'SVG_LENGTHTYPE_IN', 'SVG_LENGTHTYPE_PT', 'SVG_LENGTHTYPE_PC'].forEach(function (k, i) {
    Object.defineProperty(SVGLength, k, { value: i, enumerable: true });
    Object.defineProperty(SVGLength.prototype, k, { value: i, enumerable: true });
});
function fontSizeOf(el) {
    if (el && el.isConnected) {
        try { var f = parseFloat(global.getComputedStyle(el).fontSize); if (f > 0) return f; } catch (e) { }
    }
    return 16;
}
function viewportSize(el, dir) {
    var vp = el;
    while (vp && !(vp.localName === 'svg' && vp.namespaceURI === 'http://www.w3.org/2000/svg' && vp !== el)) vp = vp.parentElement;
    if (!vp) vp = el && el.localName === 'svg' ? el : null;
    var w = 0, h = 0;
    if (vp && vp.isConnected) {
        var vb = String(vp.getAttribute('viewBox') || '').trim().split(/[\s,]+/).map(Number);
        if (vb.length === 4 && vb.every(isFinite)) { w = vb[2]; h = vb[3]; }
        else { try { var r = vp.getBoundingClientRect(); w = r.width; h = r.height; } catch (e) { } }
    }
    if (dir === 'x') return w;
    if (dir === 'y') return h;
    return Math.sqrt((w * w + h * h) / 2);
}
function unitFactor(s, unit) {
    if (unit === 0) { var f0 = unitProbe(s.el, s.css || 'px'); return f0 === null ? 1 : f0; }
    switch (unit) {
    case 1: case 5: return 1;
    case 2: return viewportSize(s.el, s.dir) / 100;
    case 3: return fontSizeOf(s.el);
    case 4: { var fx = unitProbe(s.el, 'ex'); return fx !== null && fx > 0 ? fx : fontSizeOf(s.el) / 2; }
    case 6: return 96 / 2.54;
    case 7: return 96 / 25.4;
    case 8: return 96;
    case 9: return 4 / 3;
    case 10: return 16;
    }
    return 1;
}
function lenRead(s) { if (s.read) s.read(); }
function lenWrite(s) { if (s.write) s.write(); }
getter(SVGLength.prototype, 'unitType', function () { var s = st(this); lenRead(s); return s.unit; });
getter(SVGLength.prototype, 'value', function () { var s = st(this); lenRead(s); return s.num * unitFactor(s, s.unit); }, function (v) {
    var s = st(this);
    if (s.ro) throw noMod();
    v = finite(v, 'value');
    lenRead(s);
    var f = unitFactor(s, s.unit);
    s.num = f ? v / f : v;
    lenWrite(s);
});
getter(SVGLength.prototype, 'valueInSpecifiedUnits', function () { var s = st(this); lenRead(s); return s.num; }, function (v) {
    var s = st(this);
    if (s.ro) throw noMod();
    v = finite(v, 'valueInSpecifiedUnits');
    lenRead(s);
    s.num = v;
    lenWrite(s);
});
getter(SVGLength.prototype, 'valueAsString', function () { var s = st(this); lenRead(s); return serializeLength(s.num, s.unit, s.css); }, function (v) {
    var s = st(this);
    if (s.ro) throw noMod();
    var p = parseLength(v);
    if (!p) throw new DE("Failed to set the 'valueAsString' property on 'SVGLength': The value provided ('" + v + "') is invalid.", 'SyntaxError');
    s.num = p.num; s.unit = p.unit; s.css = p.css;
    lenWrite(s);
});
function unitArg(u, max) {
    var n = Number(u);
    if (!isFinite(n)) n = 0;
    n = Math.trunc(n) % 65536;
    if (n < 0) n += 65536;
    if (n < 1 || n > max) throw new DE('The unit type is not supported.', 'NotSupportedError');
    return n;
}
define(SVGLength.prototype, 'newValueSpecifiedUnits', Object.defineProperty(function newValueSpecifiedUnits(unitType, value) {
    var s = st(this);
    if (arguments.length < 2) throw TE("Failed to execute 'newValueSpecifiedUnits' on 'SVGLength': 2 arguments required.");
    if (s.ro) throw noMod();
    var v = Number(value);
    if (!isFinite(v)) throw TE("Failed to execute 'newValueSpecifiedUnits' on 'SVGLength': The provided float value is non-finite.");
    var u = unitArg(unitType, 10);
    s.num = v; s.unit = u; s.css = undefined;
    lenWrite(s);
}, 'length', { value: 2 }));
define(SVGLength.prototype, 'convertToSpecifiedUnits', Object.defineProperty(function convertToSpecifiedUnits(unitType) {
    var s = st(this);
    if (arguments.length < 1) throw TE("Failed to execute 'convertToSpecifiedUnits' on 'SVGLength': 1 argument required.");
    if (s.ro) throw noMod();
    var u = unitArg(unitType, 10);
    lenRead(s);
    var px = s.num * unitFactor(s, s.unit), f = unitFactor(s, u);
    s.num = f ? px / f : 0; s.unit = u; s.css = undefined;
    lenWrite(s);
}, 'length', { value: 1 }));
function newLength(el, dir) { return make(SVGLength, { num: 0, unit: 1, el: el, dir: dir || 'other', ro: false }); }

/* ================================================================ SVGAngle */
var ANG_UNITS = ['', '', 'deg', 'rad', 'grad'];
var ANG_RE = /^([+-]?(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?)(deg|rad|grad|turn)?$/i;
function parseAngle(str) {
    var m = ANG_RE.exec(String(str).trim());
    if (!m) return null;
    var u = m[2] ? m[2].toLowerCase() : '', n = Number(m[1]);
    if (u === 'turn') return { num: n * 360, unit: 2 };
    return { num: n, unit: u === '' ? 1 : ANG_UNITS.indexOf(u) };
}
/* (a float's range: a unit conversion that overflows it, clamped) */
var F_MAX = 3.4028234663852886e+38;
function clampF(v) { return v > F_MAX ? F_MAX : v < -F_MAX ? -F_MAX : v; }
function angFactor(u) { return u === 3 ? 180 / Math.PI : u === 4 ? 0.9 : 1; }
var SVGAngle = iface('SVGAngle', illegal('SVGAngle'));
['SVG_ANGLETYPE_UNKNOWN', 'SVG_ANGLETYPE_UNSPECIFIED', 'SVG_ANGLETYPE_DEG', 'SVG_ANGLETYPE_RAD', 'SVG_ANGLETYPE_GRAD'].forEach(function (k, i) {
    Object.defineProperty(SVGAngle, k, { value: i, enumerable: true });
    Object.defineProperty(SVGAngle.prototype, k, { value: i, enumerable: true });
});
getter(SVGAngle.prototype, 'unitType', function () { var s = st(this); lenRead(s); return s.unit; });
getter(SVGAngle.prototype, 'value', function () { var s = st(this); lenRead(s); return clampF(s.num * angFactor(s.unit)); }, function (v) {
    var s = st(this);
    if (s.ro) throw noMod();
    v = finite(v, 'value');
    lenRead(s);
    s.num = clampF(v / angFactor(s.unit));
    lenWrite(s);
});
getter(SVGAngle.prototype, 'valueInSpecifiedUnits', function () { var s = st(this); lenRead(s); return s.num; }, function (v) {
    var s = st(this);
    if (s.ro) throw noMod();
    s.num = finite(v, 'valueInSpecifiedUnits');
    lenWrite(s);
});
getter(SVGAngle.prototype, 'valueAsString', function () { var s = st(this); lenRead(s); return fmt(s.num) + ANG_UNITS[s.unit]; }, function (v) {
    var s = st(this);
    if (s.ro) throw noMod();
    var p = parseAngle(v);
    if (!p) throw new DE("Failed to set the 'valueAsString' property on 'SVGAngle': The value provided ('" + v + "') is invalid.", 'SyntaxError');
    s.num = p.num; s.unit = p.unit;
    lenWrite(s);
});
define(SVGAngle.prototype, 'newValueSpecifiedUnits', Object.defineProperty(function newValueSpecifiedUnits(unitType, value) {
    var s = st(this);
    if (arguments.length < 2) throw TE("Failed to execute 'newValueSpecifiedUnits' on 'SVGAngle': 2 arguments required.");
    if (s.ro) throw noMod();
    var v = Number(value);
    if (!isFinite(v)) throw TE("Failed to execute 'newValueSpecifiedUnits' on 'SVGAngle': The provided float value is non-finite.");
    var u = unitArg(unitType, 4);
    s.num = v; s.unit = u;
    lenWrite(s);
}, 'length', { value: 2 }));
define(SVGAngle.prototype, 'convertToSpecifiedUnits', Object.defineProperty(function convertToSpecifiedUnits(unitType) {
    var s = st(this);
    if (arguments.length < 1) throw TE("Failed to execute 'convertToSpecifiedUnits' on 'SVGAngle': 1 argument required.");
    if (s.ro) throw noMod();
    var u = unitArg(unitType, 4);
    lenRead(s);
    var deg = s.num * angFactor(s.unit);
    s.num = clampF(deg / angFactor(u)); s.unit = u;
    lenWrite(s);
}, 'length', { value: 1 }));
function newAngle() { return make(SVGAngle, { num: 0, unit: 1, ro: false }); }

/* ================================================================ SVGPreserveAspectRatio */
var ALIGNS = ['', 'none', 'xMinYMin', 'xMidYMin', 'xMaxYMin', 'xMinYMid', 'xMidYMid', 'xMaxYMid', 'xMinYMax', 'xMidYMax', 'xMaxYMax'];
var SVGPreserveAspectRatio = iface('SVGPreserveAspectRatio', illegal('SVGPreserveAspectRatio'));
['SVG_PRESERVEASPECTRATIO_UNKNOWN', 'SVG_PRESERVEASPECTRATIO_NONE', 'SVG_PRESERVEASPECTRATIO_XMINYMIN', 'SVG_PRESERVEASPECTRATIO_XMIDYMIN',
 'SVG_PRESERVEASPECTRATIO_XMAXYMIN', 'SVG_PRESERVEASPECTRATIO_XMINYMID', 'SVG_PRESERVEASPECTRATIO_XMIDYMID', 'SVG_PRESERVEASPECTRATIO_XMAXYMID',
 'SVG_PRESERVEASPECTRATIO_XMINYMAX', 'SVG_PRESERVEASPECTRATIO_XMIDYMAX', 'SVG_PRESERVEASPECTRATIO_XMAXYMAX'].forEach(function (k, i) {
    Object.defineProperty(SVGPreserveAspectRatio, k, { value: i, enumerable: true });
    Object.defineProperty(SVGPreserveAspectRatio.prototype, k, { value: i, enumerable: true });
});
['SVG_MEETORSLICE_UNKNOWN', 'SVG_MEETORSLICE_MEET', 'SVG_MEETORSLICE_SLICE'].forEach(function (k, i) {
    Object.defineProperty(SVGPreserveAspectRatio, k, { value: i, enumerable: true });
    Object.defineProperty(SVGPreserveAspectRatio.prototype, k, { value: i, enumerable: true });
});
function parsePAR(v) {
    var t = String(v === null || v === undefined ? '' : v).trim().split(/\s+/);
    var a = ALIGNS.indexOf(t[0]), m = t[1] === undefined ? 1 : t[1] === 'meet' ? 1 : t[1] === 'slice' ? 2 : 0;
    if (a <= 0 || m === 0 || t.length > 2) return { align: 6, meet: 1 };
    return { align: a, meet: m };
}
['align', 'meetOrSlice'].forEach(function (k) {
    getter(SVGPreserveAspectRatio.prototype, k, function () { var s = st(this); lenRead(s); return k === 'align' ? s.align : s.meet; }, function (v) {
        var s = st(this);
        if (s.ro) throw noMod();
        var n = Math.trunc(Number(v)) || 0;
        if (k === 'align' ? (n < 1 || n > 10) : (n < 1 || n > 2)) throw TE("Failed to set the '" + k + "' property on 'SVGPreserveAspectRatio': The enumeration value provided is invalid.");
        lenRead(s);
        if (k === 'align') s.align = n; else s.meet = n;
        lenWrite(s);
    });
});

/* ================================================================ lists */
function listIface(name, itemC, parseItem, serializeItem, newItem, splitter) {
    var L = iface(name, illegal(name));
    /* (s: { items: [item states], src, last, ro, sep }) */
    var sync = function (s) {
        if (!s.src) return;
        var v = s.src.get();
        if (v === s.last) return;
        s.last = v;
        var old = s.items, fresh = [];
        var str = v === null ? '' : String(v).trim();
        /* (systemLanguage: a set of comma-separated tokens, each trimmed) */
        var parts = s.src.comma ? (v === null ? [] : String(v).split(',').map(function (t) { return t.replace(/^[\t\n\f\r ]+|[\t\n\f\r ]+$/g, ''); })) : str === '' ? [] : splitter ? splitter(str) : name === 'SVGStringList' ? str.split(/[\x20\x09\x0A\x0C\x0D]+/) : str.split(/[\s,]+/);
        if (parts === null) parts = [];
        for (var i = 0; i < parts.length; i++) {
            var p = parseItem(parts[i]);
            if (p === null) { fresh = []; break; }
            fresh.push(p);
        }
        /* (the items script holds stay the list's, their values the new ones: as many as there still are) */
        s.items = fresh.map(function (p, k) {
            var it = old[k];
            if (!it || it.detached || itemC === null) return p;
            Object.keys(p).forEach(function (key) { it[key] = p[key]; });
            return it;
        });
        /* (the ones past the new end: detached, their values kept, no longer the element's nor read only) */
        for (var j = fresh.length; j < old.length; j++) {
            old[j].detached = true;
            old[j].ro = false;
            if (itemC === 'point') old[j].list = null;
        }
    };
    var flush = function (s) {
        if (!s.src) return;
        var str = s.items.map(serializeItem).join(' ');
        s.last = str;
        s.src.set(str);
    };
    var wrap = function (s, it) {
        if (itemC === null) return it.str;
        if (itemC === 'point') return pointObj(s, it, flush, sync);
        if (!it.obj) {
            it.list = s;
            /* (a length's: the element its relative units are of) */
            if (it.el === undefined && s.src && s.src.el) it.el = s.src.el;
            /* (a held item reads what the attribute says now: SVG 2 4.5.10 "synchronize") */
            it.read = function () { if (!it.detached) sync(s); };
            it.write = function () { if (!it.detached) flush(s); };
            it.ro = s.ro;
            it.obj = make(itemC, it);
        }
        return it.obj;
    };
    var adopt = function (s, item) {
        /* (an item: a new one, the value copied in; the list's own from then on) */
        if (itemC === null) return { str: String(item) };
        if (itemC === 'point') {
            if (!(global.DOMPointReadOnly && item instanceof global.DOMPointReadOnly)) throw TE("Failed to execute on '" + name + "': parameter 1 is not of type 'DOMPoint'.");
            var pit = { x: Number(item.x), y: Number(item.y) };
            /* (a DOMPoint of no list: that very object the list's item, its x and y the item's own from now on) */
            if (global.DOMPoint && item instanceof global.DOMPoint && !Object.prototype.hasOwnProperty.call(item, 'x')) {
                pit.list = s;
                ['x', 'y'].forEach(function (k) {
                    Object.defineProperty(item, k, { configurable: true, enumerable: true,
                        get: function () { if (pit.list !== null) sync(s); return pit[k]; },
                        set: function (v) { if (pit.list !== null) sync(s); if (s.ro && pit.list !== null) throw noMod(); pit[k] = Number(v); if (pit.list !== null) flush(s); } });
                });
                pit.obj = item;
            }
            return pit;
        }
        var o = S.get(item);
        if (!o || !(item instanceof itemC)) throw TE("Failed to execute on '" + name + "': parameter is not of the item type.");
        /* (one in no list and no attribute's own: that very object, the list's from now on, SVG 2 4.5.10) */
        if ((!o.list || o.detached) && !o.el && !o.owner && !o.ro && !o.src) {
            if (o.read) o.read();
            o.list = s; o.detached = false; o.ro = s.ro; o.obj = item;
            o.read = function () { if (!o.detached) sync(s); };
            o.write = function () { if (!o.detached) flush(s); };
            return o;
        }
        var copy = newItem();
        Object.keys(o).forEach(function (k) { if (k !== 'obj' && k !== 'list' && k !== 'read' && k !== 'write' && k !== 'ro' && k !== 'detached' && k !== 'mobj') copy[k] = Array.isArray(o[k]) ? o[k].slice() : o[k]; });
        if (o.read) { o.read(); copy.num = o.num; copy.unit = o.unit; }
        return copy;
    };
    var check = function (s) { if (s.ro) throw noMod(); };
    var idx = function (s, i, len) {
        i = Number(i) >>> 0;
        if (i >= len) throw new DE('The index provided is greater than the maximum bound.', 'IndexSizeError');
        return i;
    };
    getter(L.prototype, 'length', function () { var s = st(this); sync(s); return s.items.length; });
    getter(L.prototype, 'numberOfItems', function () { var s = st(this); sync(s); return s.items.length; });
    var m = function (k, n, f) {
        define(L.prototype, k, Object.defineProperty(function () {
            var s = st(this);
            if (arguments.length < n) throw TE("Failed to execute '" + k + "' on '" + name + "': " + n + ' argument(s) required.');
            sync(s);
            return f.apply(null, [s].concat(Array.prototype.slice.call(arguments)));
        }, 'name', { value: k }));
        Object.defineProperty(L.prototype[k], 'length', { value: n });
    };
    m('clear', 0, function (s) { check(s); s.items.forEach(function (it) { it.detached = true; }); s.items = []; flush(s); });
    m('initialize', 1, function (s, item) { check(s); var it = adopt(s, item); s.items = [it]; flush(s); return wrap(s, it); });
    m('getItem', 1, function (s, i) { return wrap(s, s.items[idx(s, i, s.items.length)]); });
    m('insertItemBefore', 2, function (s, item, i) {
        check(s);
        var it = adopt(s, item);
        i = Number(i) >>> 0;
        if (i > s.items.length) i = s.items.length;
        s.items.splice(i, 0, it);
        flush(s);
        return wrap(s, it);
    });
    m('replaceItem', 2, function (s, item, i) {
        check(s);
        i = idx(s, i, s.items.length);
        var it = adopt(s, item);
        s.items[i] = it;
        flush(s);
        return wrap(s, it);
    });
    m('removeItem', 1, function (s, i) {
        check(s);
        i = idx(s, i, s.items.length);
        var it = s.items.splice(i, 1)[0];
        flush(s);
        var r = wrap(s, it);
        if (itemC !== null) { it.list = null; it.write = null; it.ro = false; }
        return r;
    });
    m('appendItem', 1, function (s, item) { check(s); var it = adopt(s, item); s.items.push(it); flush(s); return wrap(s, it); });
    Object.defineProperty(L.prototype, Symbol.iterator, { value: Array.prototype[Symbol.iterator], writable: true, configurable: true });
    L.__hooks = { sync: sync, flush: flush, wrap: wrap, adopt: adopt, check: check, m: m };
    var make_ = function (src, ro) {
        var s = { items: [], src: src, last: undefined, ro: !!ro };
        var target = Object.create(L.prototype);
        S.set(target, s);
        /* (indexed properties: getItem's and replaceItem's) */
        var px = new Proxy(target, {
            get: function (t, p, r) {
                if (typeof p === 'string' && /^(0|[1-9]\d*)$/.test(p)) { sync(s); var i = +p; return i < s.items.length ? wrap(s, s.items[i]) : undefined; }
                return Reflect.get(t, p, r === px ? t : r);
            },
            set: function (t, p, v, r) {
                if (typeof p === 'string' && /^(0|[1-9]\d*)$/.test(p)) {
                    sync(s);
                    check(s);
                    var i = +p;
                    if (i >= s.items.length) throw TE("Failed to set an indexed property on '" + name + "': Index is out of range.");
                    s.items[i] = adopt(s, v);
                    flush(s);
                    return true;
                }
                return Reflect.set(t, p, v, r === px ? t : r);
            },
            has: function (t, p) {
                if (typeof p === 'string' && /^(0|[1-9]\d*)$/.test(p)) { sync(s); return +p < s.items.length; }
                return Reflect.has(t, p);
            },
            getOwnPropertyDescriptor: function (t, p) {
                if (typeof p === 'string' && /^(0|[1-9]\d*)$/.test(p)) {
                    sync(s);
                    if (+p < s.items.length) return { value: wrap(s, s.items[+p]), writable: !s.ro, enumerable: true, configurable: true };
                    return undefined;
                }
                return Reflect.getOwnPropertyDescriptor(t, p);
            },
            ownKeys: function (t) { sync(s); var k = []; for (var i = 0; i < s.items.length; i++) k.push(String(i)); return k.concat(Reflect.ownKeys(t)); }
        });
        S.set(px, s);
        return px;
    };
    return make_;
}
var makeNumberList = listIface('SVGNumberList', SVGNumber, function (t) { var n = Number(t); return t !== '' && isFinite(n) ? { num: n } : null; },
    function (it) { return fmt(it.num); }, function () { return { num: 0 }; });
var makeLengthList = listIface('SVGLengthList', SVGLength, function (t) { var p = parseLength(t); return p ? { num: p.num, unit: p.unit, css: p.css, dir: 'other' } : null; },
    function (it) { return serializeLength(it.num, it.unit, it.css); }, function () { return { num: 0, unit: 1 }; });
var makeStringList = listIface('SVGStringList', null, function (t) { return { str: t }; }, function (it) { return it.str; }, null);
/* (an SVGPointList's item: a DOMPoint, live) */
function pointObj(s, it, flush, sync) {
    if (it.obj) return it.obj;
    var dp = new global.DOMPoint();
    var px = new Proxy(dp, {
        get: function (t, p) {
            if (sync && it.list !== null) sync(s);
            if (p === 'x' || p === 'y') return it[p];
            t.x = it.x; t.y = it.y;
            var v = Reflect.get(t, p, t);
            return typeof v === 'function' ? function () { t.x = it.x; t.y = it.y; return v.apply(t, arguments); } : v;
        },
        set: function (t, p, v) {
            if (p === 'x' || p === 'y') {
                if (sync && it.list !== null) sync(s);
                if (s.ro && it.list !== null) throw noMod();
                it[p] = Number(v);
                if (it.list !== null) flush(s);
                return true;
            }
            return Reflect.set(t, p, v, t);
        }
    });
    it.list = s;
    it.obj = px;
    return px;
}
/* (points: pairs of numbers, up to the first error; an odd one out dropped, SVG 2 10.7) */
function splitPoints(str) {
    /* (a separator before the first coordinate: an error there, no points) */
    if (/^[\s]*,/.test(str)) return [];
    var toks = str.split(/[\s,]+/).filter(Boolean), out = [];
    for (var i = 0; i + 1 < toks.length; i += 2) {
        var x = Number(toks[i]), y = Number(toks[i + 1]);
        if (!isFinite(x) || !isFinite(y) || !/^[+-]?(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?$/.test(toks[i]) || !/^[+-]?(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?$/.test(toks[i + 1])) break;
        out.push({ x: x, y: y });
    }
    return out;
}
var makePointList = listIface('SVGPointList', 'point', function (p) { return p; }, function (it) { return fmt(it.x) + ',' + fmt(it.y); }, null, splitPoints);
function pointList(el, ro) { return cached(el, ro ? 'PLa' : 'PL', function () { return makePointList(ro ? animSource(el, 'points') : attrSource(el, 'points'), ro); }); }
['SVGPolylineElement', 'SVGPolygonElement'].forEach(function (n) {
    var C = global[n];
    if (typeof C !== 'function') return;
    getter(C.prototype, 'points', function () { if (!(this instanceof C)) throw TE('Illegal invocation'); return pointList(this, false); });
    getter(C.prototype, 'animatedPoints', function () { if (!(this instanceof C)) throw TE('Illegal invocation'); return pointList(this, true); });
});

/* ================================================================ transforms */
var T_TYPES = ['unknown', 'matrix', 'translate', 'scale', 'rotate', 'skewX', 'skewY'];
var SVGTransform = iface('SVGTransform', illegal('SVGTransform'));
['SVG_TRANSFORM_UNKNOWN', 'SVG_TRANSFORM_MATRIX', 'SVG_TRANSFORM_TRANSLATE', 'SVG_TRANSFORM_SCALE', 'SVG_TRANSFORM_ROTATE',
 'SVG_TRANSFORM_SKEWX', 'SVG_TRANSFORM_SKEWY'].forEach(function (k, i) {
    Object.defineProperty(SVGTransform, k, { value: i, enumerable: true });
    Object.defineProperty(SVGTransform.prototype, k, { value: i, enumerable: true });
});
function rad(a) { return a * Math.PI / 180; }
function tmatrix(type, v) {
    /* (the matrix of one transform function: v its arguments) */
    switch (type) {
    case 1: return v.slice(0, 6);
    case 2: return [1, 0, 0, 1, v[0], v.length > 1 ? v[1] : 0];
    case 3: return [v[0], 0, 0, v.length > 1 ? v[1] : v[0], 0, 0];
    case 4: {
        var a = rad(v[0]), c = Math.cos(a), s = Math.sin(a), cx = v[1] || 0, cy = v[2] || 0;
        return [c, s, -s, c, cx - c * cx + s * cy, cy - s * cx - c * cy];
    }
    case 5: return [1, 0, Math.tan(rad(v[0])), 1, 0, 0];
    case 6: return [1, Math.tan(rad(v[0])), 0, 1, 0, 0];
    }
    return [1, 0, 0, 1, 0, 0];
}
function tItem(type, v) {
    var it = { type: type, m: tmatrix(type, v), angle: type >= 4 ? v[0] : 0, cx: type === 4 ? v[1] || 0 : 0, cy: type === 4 ? v[2] || 0 : 0 };
    return it;
}
var TF_RE = /^\s*(matrix|translate|scale|rotate|skewX|skewY)\s*\(([^)]*)\)\s*,?/;
var TF_COUNTS = { matrix: [6], translate: [1, 2], scale: [1, 2], rotate: [1, 3], skewX: [1], skewY: [1] };
function splitTransforms(str) {
    var out = [], rest = str;
    while (rest.replace(/^[\s,]+/, '') !== '') {
        var mm = TF_RE.exec(rest);
        if (!mm) return null;
        var args = mm[2].trim() === '' ? [] : mm[2].trim().split(/\s*,\s*|\s+/);
        if (TF_COUNTS[mm[1]].indexOf(args.length) < 0) return null;
        var nums = args.map(Number);
        if (nums.some(function (n) { return !isFinite(n); })) return null;
        out.push({ t: T_TYPES.indexOf(mm[1]), v: nums });
        rest = rest.slice(mm[0].length);
    }
    return out;
}
function serializeTransform(it) {
    var m = it.m;
    switch (it.type) {
    case 2: return 'translate(' + fmt(m[4]) + ' ' + fmt(m[5]) + ')';
    case 3: return 'scale(' + fmt(m[0]) + ' ' + fmt(m[3]) + ')';
    case 4: return 'rotate(' + fmt(it.angle) + (it.cx || it.cy ? ' ' + fmt(it.cx) + ' ' + fmt(it.cy) : '') + ')';
    case 5: return 'skewX(' + fmt(it.angle) + ')';
    case 6: return 'skewY(' + fmt(it.angle) + ')';
    }
    return 'matrix(' + m.map(fmt).join(' ') + ')';
}
function tWrite(s) { if (s.write) s.write(); }
function tCheck(s) { if (s.ro) throw noMod(); }
/* (the transform's matrix: a DOMMatrix, live, a change to it the transform's own) */
var MKEYS = { a: 0, b: 1, c: 2, d: 3, e: 4, f: 5, m11: 0, m12: 1, m21: 2, m22: 3, m41: 4, m42: 5 };
function matrixOf(s) {
    if (s.mobj) return s.mobj;
    var DM = global.DOMMatrix;
    var dm = new DM();
    var load = function () { var m = s.m; dm.a = m[0]; dm.b = m[1]; dm.c = m[2]; dm.d = m[3]; dm.e = m[4]; dm.f = m[5]; };
    var px = new Proxy(dm, {
        get: function (t, p) {
            if (typeof p === 'string' && Object.prototype.hasOwnProperty.call(MKEYS, p)) return s.m[MKEYS[p]];
            load();
            var v = Reflect.get(t, p, t);
            if (typeof v !== 'function') return v;
            /* (an in-place operation: the transform's matrix from then on) */
            var inPlace = /Self$/.test(p) || p === 'setMatrixValue';
            return function () {
                load();
                var r = v.apply(t, arguments);
                if (inPlace) { tCheck(s); s.m = [t.a, t.b, t.c, t.d, t.e, t.f]; s.type = 1; s.angle = 0; tWrite(s); return px; }
                return r;
            };
        },
        set: function (t, p, v) {
            if (typeof p === 'string' && Object.prototype.hasOwnProperty.call(MKEYS, p)) {
                tCheck(s);
                s.m[MKEYS[p]] = Number(v);
                s.type = 1; s.angle = 0;
                tWrite(s);
                return true;
            }
            return Reflect.set(t, p, v, t);
        }
    });
    s.mobj = px;
    return px;
}
getter(SVGTransform.prototype, 'type', function () { return st(this).type; });
getter(SVGTransform.prototype, 'angle', function () { return st(this).angle; });
getter(SVGTransform.prototype, 'matrix', function () { return matrixOf(st(this)); });
function tSet(name, n, f) {
    define(SVGTransform.prototype, name, Object.defineProperty(function () {
        var s = st(this);
        if (arguments.length < n) throw TE("Failed to execute '" + name + "' on 'SVGTransform': " + n + ' argument(s) required.');
        tCheck(s);
        var a = Array.prototype.slice.call(arguments, 0, n).map(function (x) { return finite(x, name); });
        f(s, a);
        tWrite(s);
    }, 'name', { value: name }));
    Object.defineProperty(SVGTransform.prototype[name], 'length', { value: n });
}
function matrixInit(m) {
    var o = m === undefined || m === null ? {} : m;
    var g = function (k, k2, d) { var v = o[k] !== undefined ? o[k] : o[k2] !== undefined ? o[k2] : d; return Number(v); };
    return [g('a', 'm11', 1), g('b', 'm12', 0), g('c', 'm21', 0), g('d', 'm22', 1), g('e', 'm41', 0), g('f', 'm42', 0)];
}
define(SVGTransform.prototype, 'setMatrix', Object.defineProperty(function setMatrix() {
    var matrix = arguments[0];
    var s = st(this);
    tCheck(s);
    var v = matrixInit(matrix);
    if (v.some(function (x) { return !isFinite(x); })) throw TE("Failed to execute 'setMatrix' on 'SVGTransform': The matrix is not finite.");
    s.type = 1; s.m = v; s.angle = 0;
    tWrite(s);
}, 'name', { value: 'setMatrix' }));
tSet('setTranslate', 2, function (s, a) { var it = tItem(2, a); s.type = 2; s.m = it.m; s.angle = 0; });
tSet('setScale', 2, function (s, a) { var it = tItem(3, a); s.type = 3; s.m = it.m; s.angle = 0; });
tSet('setRotate', 3, function (s, a) { var it = tItem(4, a); s.type = 4; s.m = it.m; s.angle = a[0]; s.cx = a[1]; s.cy = a[2]; });
tSet('setSkewX', 1, function (s, a) { var it = tItem(5, a); s.type = 5; s.m = it.m; s.angle = a[0]; });
tSet('setSkewY', 1, function (s, a) { var it = tItem(6, a); s.type = 6; s.m = it.m; s.angle = a[0]; });
function newTransform(type, v) { var it = tItem(type, v); it.ro = false; return make(SVGTransform, it); }
var makeTransformList = listIface('SVGTransformList', SVGTransform,
    function (p) { return tItem(p.t, p.v); }, serializeTransform, function () { return tItem(1, [1, 0, 0, 1, 0, 0]); }, splitTransforms);
(function () {
    var L = global.SVGTransformList, H = L && L.__hooks;
    if (!H) return;
    delete L.__hooks;
    H.m('createSVGTransformFromMatrix', 0, function (s, matrix) {
        var v = matrixInit(matrix);
        return newTransform(1, v);
    });
    H.m('consolidate', 0, function (s) {
        H.check(s);
        if (!s.items.length) return null;
        var r = [1, 0, 0, 1, 0, 0];
        s.items.forEach(function (it) {
            var m = it.m;
            r = [r[0] * m[0] + r[2] * m[1], r[1] * m[0] + r[3] * m[1], r[0] * m[2] + r[2] * m[3], r[1] * m[2] + r[3] * m[3],
                 r[0] * m[4] + r[2] * m[5] + r[4], r[1] * m[4] + r[3] * m[5] + r[5]];
        });
        s.items.forEach(function (it) { it.detached = true; });
        var it = tItem(1, r);
        s.items = [it];
        H.flush(s);
        return H.wrap(s, it);
    });
})();
var SATL = animated('SVGAnimatedTransformList', { baseVal: [function () { return st(this).base; }], animVal: [function () { return st(this).anim; }] });
function animatedTransformList(el, attr) {
    return cached(el, 'TL' + attr, function () { var src = attrSource(el, attr); return make(SATL, { base: makeTransformList(src, false), anim: makeTransformList(animSource(el, attr), true) }); });
}

/* ================================================================ SVGAnimated* */
function animated(name, props) {
    var C = iface(name, illegal(name));
    Object.keys(props).forEach(function (k) { getter(C.prototype, k, props[k][0], props[k][1]); });
    return C;
}
var SAL = animated('SVGAnimatedLength', { baseVal: [function () { return st(this).base; }], animVal: [function () { return st(this).anim; }] });
var SAN = animated('SVGAnimatedNumber', {
    baseVal: [function () { return st(this).read(); }, function (v) { var s = st(this); s.write(finite(v, 'baseVal')); }],
    animVal: [function () { return st(this).read(true); }] });
var SAI = animated('SVGAnimatedInteger', {
    baseVal: [function () { return st(this).read(); }, function (v) { var s = st(this); var n = Number(v); if (!isFinite(n)) n = 0; s.write(Math.trunc(n) | 0); }],
    animVal: [function () { return st(this).read(true); }] });
var SAB = animated('SVGAnimatedBoolean', {
    baseVal: [function () { return st(this).read(); }, function (v) { st(this).write(!!v); }],
    animVal: [function () { return st(this).read(true); }] });
var SAA = animated('SVGAnimatedAngle', { baseVal: [function () { return st(this).base; }], animVal: [function () { return st(this).anim; }] });
var SAR = animated('SVGAnimatedRect', { baseVal: [function () { return st(this).base(); }], animVal: [function () { return st(this).anim(); }] });
var SALL = animated('SVGAnimatedLengthList', { baseVal: [function () { return st(this).base; }], animVal: [function () { return st(this).anim; }] });
var SANL = animated('SVGAnimatedNumberList', { baseVal: [function () { return st(this).base; }], animVal: [function () { return st(this).anim; }] });
var SAP = animated('SVGAnimatedPreserveAspectRatio', { baseVal: [function () { return st(this).base; }], animVal: [function () { return st(this).anim; }] });

/* ---- the reflected values, one object per element and attribute ---- */
var CACHE = new WeakMap();
function cached(el, key, f) {
    var m = CACHE.get(el);
    if (!m) { m = {}; CACHE.set(el, m); }
    return m[key] || (m[key] = f());
}
function lengthState(el, attr, dir, dflt, ro) {
    var s = { num: 0, unit: 1, el: el, dir: dir, ro: !!ro };
    /* (a negative size or radius: an invalid value, the initial one instead) */
    var nonNeg = attr === 'width' || attr === 'height' || attr === 'r' || attr === 'rx' || attr === 'ry';
    s.read = function () { var p = parseLength(ro ? animGet(el, attr) : el.getAttribute(attr)); var d = dflt ? parseLength(dflt) : null; if (p && nonNeg && p.num < 0) p = null; if (!p) p = d || { num: 0, unit: 1 }; s.num = p.num; s.unit = p.unit; s.css = p.css; };
    s.write = ro ? null : function () { el.setAttribute(attr, serializeLength(s.num, s.unit, s.css)); };
    return s;
}
function animatedLength(el, attr, dir, dflt) {
    return cached(el, 'L' + attr, function () {
        return make(SAL, { base: make(SVGLength, lengthState(el, attr, dir, dflt, false)), anim: make(SVGLength, lengthState(el, attr, dir, dflt, true)) });
    });
}
function animatedNumber(el, attr, dflt) {
    return cached(el, 'N' + attr, function () {
        return make(SAN, { read: function (an) { var v = an ? animGet(el, attr) : el.getAttribute(attr), t = v === null ? '' : String(v).trim(), n = /^[+-]?(\d+(\.\d+)?|\.\d+)([eE][+-]?\d+)?$/.test(t) ? Number(t) : NaN; return isFinite(n) ? n : dflt; },
                            write: function (n) { el.setAttribute(attr, fmt(n)); } });
    });
}
function animatedInteger(el, attr, dflt) {
    return cached(el, 'I' + attr, function () {
        return make(SAI, { read: function (an) { var v = an ? animGet(el, attr) : el.getAttribute(attr); return v !== null && /^\s*[+-]?\d+\s*$/.test(v) ? parseInt(v, 10) : dflt; },
                            write: function (n) { el.setAttribute(attr, String(n)); } });
    });
}
function animatedBoolean(el, attr) {
    return cached(el, 'B' + attr, function () {
        return make(SAB, { read: function (an) { return (an ? animGet(el, attr) : el.getAttribute(attr)) === 'true'; }, write: function (b) { el.setAttribute(attr, b ? 'true' : 'false'); } });
    });
}
function animatedAngle(el, attr) {
    var mk = function (ro) {
        var s = { num: 0, unit: 1, ro: ro };
        s.read = function () { var v = ro ? animGet(el, attr) : el.getAttribute(attr), p = v === null ? null : parseAngle(v); if (!p) p = { num: 0, unit: 1 }; s.num = p.num; s.unit = p.unit; };
        s.write = ro ? null : function () { el.setAttribute(attr, fmt(s.num) + ANG_UNITS[s.unit]); };
        return make(SVGAngle, s);
    };
    return cached(el, 'A' + attr, function () { return make(SAA, { base: mk(false), anim: mk(true) }); });
}
function animatedRect(el, attr) {
    return cached(el, 'R' + attr, function () {
        var parse = function (an) {
            var v = an ? animGet(el, attr) : el.getAttribute(attr);
            if (v === null) return null;
            var p = String(v).trim().split(/[\s,]+/).map(Number);
            if (p.length !== 4 || !p.every(isFinite) || p[2] < 0 || p[3] < 0) return null;
            return p;
        };
        var baseObj = null, animObj = null;
        return make(SAR, {
            /* (one object each, live: what the attribute says now (zeros when there's none), the base one's writes the attribute) */
            base: function () {
                if (!baseObj) {
                    baseObj = new global.DOMRect(0, 0, 0, 0);
                    ['x', 'y', 'width', 'height'].forEach(function (k, i) {
                        Object.defineProperty(baseObj, k, { configurable: true, enumerable: true,
                            get: function () { var p = parse(); return p ? p[i] : 0; },
                            set: function (v) {
                                var p = parse() || [0, 0, 0, 0];
                                p = p.slice(); p[i] = Number(v);
                                el.setAttribute(attr, p.map(fmt).join(' '));
                            } });
                    });
                }
                return baseObj;
            },
            anim: function () {
                if (!animObj) {
                    animObj = new global.DOMRect(0, 0, 0, 0);
                    ['x', 'y', 'width', 'height'].forEach(function (k, i) {
                        Object.defineProperty(animObj, k, { configurable: true, enumerable: true, get: function () { var p = parse(true); return p ? p[i] : 0; } });
                    });
                }
                return animObj;
            }
        });
    });
}
function animatedLengthList(el, attr) {
    return cached(el, 'LL' + attr, function () { var src = attrSource(el, attr); return make(SALL, { base: makeLengthList(src, false), anim: makeLengthList(animSource(el, attr), true) }); });
}
function animatedNumberList(el, attr) {
    return cached(el, 'NL' + attr, function () { var src = attrSource(el, attr); return make(SANL, { base: makeNumberList(src, false), anim: makeNumberList(animSource(el, attr), true) }); });
}
function animatedPAR(el, attr) {
    var mk = function (ro) {
        var s = { align: 6, meet: 1, ro: ro };
        s.read = function () { var p = parsePAR(ro ? animGet(el, attr) : el.getAttribute(attr)); s.align = p.align; s.meet = p.meet; };
        s.write = ro ? null : function () { el.setAttribute(attr, ALIGNS[s.align] + (s.align === 1 ? '' : ' ' + (s.meet === 2 ? 'slice' : 'meet'))); };
        return make(SVGPreserveAspectRatio, s);
    };
    return cached(el, 'P' + attr, function () { return make(SAP, { base: mk(false), anim: mk(true) }); });
}
function stringList(el, attr) { return cached(el, 'SL' + attr, function () { var src = attrSource(el, attr); if (attr === 'systemLanguage' && src) src.comma = true; return makeStringList(src, false); }); }

/* ================================================================ the elements' reflected attributes */
function reflect(ifaceName, list) {
    var C = global[ifaceName];
    if (typeof C !== 'function' || !C.prototype) return;
    list.forEach(function (r) {
        var k = r[0], kind = r[1], attr = r[2] || k;
        var g = function () {
            if (!(this instanceof C)) throw TE('Illegal invocation');
            switch (kind) {
            case 'Lx': return animatedLength(this, attr, 'x', r[3]);
            case 'Ly': return animatedLength(this, attr, 'y', r[3]);
            case 'Lo': return animatedLength(this, attr, 'other', r[3]);
            case 'N': return animatedNumber(this, attr, r[3] === undefined ? 0 : r[3]);
            case 'I': return animatedInteger(this, attr, r[3] === undefined ? 0 : r[3]);
            case 'B': return animatedBoolean(this, attr);
            case 'A': return animatedAngle(this, attr);
            case 'R': return animatedRect(this, attr);
            case 'LL': return animatedLengthList(this, attr);
            case 'NL': return animatedNumberList(this, attr);
            case 'P': return animatedPAR(this, attr);
            case 'SL': return stringList(this, attr);
            case 'TL': return animatedTransformList(this, attr);
            }
        };
        getter(C.prototype, k, g);
    });
}
var XYWH = [['x', 'Lx'], ['y', 'Ly'], ['width', 'Lx'], ['height', 'Ly']];
reflect('SVGRectElement', XYWH.concat([['rx', 'Lx', 'rx'], ['ry', 'Ly', 'ry']]));
reflect('SVGCircleElement', [['cx', 'Lx'], ['cy', 'Ly'], ['r', 'Lo']]);
reflect('SVGEllipseElement', [['cx', 'Lx'], ['cy', 'Ly'], ['rx', 'Lx'], ['ry', 'Ly']]);
reflect('SVGLineElement', [['x1', 'Lx'], ['y1', 'Ly'], ['x2', 'Lx'], ['y2', 'Ly']]);
reflect('SVGSVGElement', [['x', 'Lx'], ['y', 'Ly'], ['width', 'Lx', 'width', '100%'], ['height', 'Ly', 'height', '100%']]);
reflect('SVGImageElement', XYWH);
reflect('SVGForeignObjectElement', XYWH);
reflect('SVGUseElement', XYWH);
reflect('SVGPatternElement', XYWH);
reflect('SVGMaskElement', [['x', 'Lx', 'x', '-10%'], ['y', 'Ly', 'y', '-10%'], ['width', 'Lx', 'width', '120%'], ['height', 'Ly', 'height', '120%']]);
reflect('SVGFilterElement', [['x', 'Lx', 'x', '-10%'], ['y', 'Ly', 'y', '-10%'], ['width', 'Lx', 'width', '120%'], ['height', 'Ly', 'height', '120%']]);
reflect('SVGLinearGradientElement', [['x1', 'Lx', 'x1', '0%'], ['y1', 'Ly', 'y1', '0%'], ['x2', 'Lx', 'x2', '100%'], ['y2', 'Ly', 'y2', '0%']]);
reflect('SVGRadialGradientElement', [['cx', 'Lx', 'cx', '50%'], ['cy', 'Ly', 'cy', '50%'], ['r', 'Lo', 'r', '50%'], ['fx', 'Lx', 'fx', '50%'], ['fy', 'Ly', 'fy', '50%'], ['fr', 'Lo', 'fr', '0%']]);
reflect('SVGMarkerElement', [['refX', 'Lx', 'refX'], ['refY', 'Ly', 'refY'], ['markerWidth', 'Lx', 'markerWidth', '3'], ['markerHeight', 'Ly', 'markerHeight', '3'], ['orientAngle', 'A', 'orient'], ['viewBox', 'R'], ['preserveAspectRatio', 'P']]);
reflect('SVGTextPositioningElement', [['x', 'LL'], ['y', 'LL'], ['dx', 'LL'], ['dy', 'LL'], ['rotate', 'NL']]);
reflect('SVGTextContentElement', [['textLength', 'Lo', 'textLength']]);
reflect('SVGTextPathElement', [['startOffset', 'Lo', 'startOffset']]);
reflect('SVGGeometryElement', [['pathLength', 'N', 'pathLength']]);
reflect('SVGStopElement', [['offset', 'N', 'offset']]);
reflect('SVGSVGElement', [['viewBox', 'R'], ['preserveAspectRatio', 'P']]);
reflect('SVGSymbolElement', [['viewBox', 'R'], ['preserveAspectRatio', 'P']]);
reflect('SVGPatternElement', [['viewBox', 'R'], ['preserveAspectRatio', 'P']]);
reflect('SVGViewElement', [['viewBox', 'R'], ['preserveAspectRatio', 'P']]);
reflect('SVGImageElement', [['preserveAspectRatio', 'P']]);
reflect('SVGFEImageElement', [['preserveAspectRatio', 'P']]);
['SVGFEBlendElement', 'SVGFEColorMatrixElement', 'SVGFEComponentTransferElement', 'SVGFECompositeElement', 'SVGFEConvolveMatrixElement',
 'SVGFEDiffuseLightingElement', 'SVGFEDisplacementMapElement', 'SVGFEDropShadowElement', 'SVGFEFloodElement', 'SVGFEGaussianBlurElement',
 'SVGFEImageElement', 'SVGFEMergeElement', 'SVGFEMorphologyElement', 'SVGFEOffsetElement', 'SVGFESpecularLightingElement', 'SVGFETileElement',
 'SVGFETurbulenceElement'].forEach(function (n) {
    reflect(n, [['x', 'Lx', 'x', '0%'], ['y', 'Ly', 'y', '0%'], ['width', 'Lx', 'width', '100%'], ['height', 'Ly', 'height', '100%']]);
});
reflect('SVGFEGaussianBlurElement', [['stdDeviationX', 'N', 'stdDeviation'], ['stdDeviationY', 'N', 'stdDeviation']]);
reflect('SVGFEOffsetElement', [['dx', 'N'], ['dy', 'N']]);
reflect('SVGFEDropShadowElement', [['dx', 'N', 'dx', 2], ['dy', 'N', 'dy', 2], ['stdDeviationX', 'N', 'stdDeviation', 2], ['stdDeviationY', 'N', 'stdDeviation', 2]]);
reflect('SVGFECompositeElement', [['k1', 'N'], ['k2', 'N'], ['k3', 'N'], ['k4', 'N']]);
reflect('SVGFEDisplacementMapElement', [['scale', 'N']]);
reflect('SVGFETurbulenceElement', [['baseFrequencyX', 'N', 'baseFrequency'], ['baseFrequencyY', 'N', 'baseFrequency'], ['numOctaves', 'I', 'numOctaves', 1], ['seed', 'N']]);
reflect('SVGFEColorMatrixElement', [['values', 'NL']]);
reflect('SVGFEConvolveMatrixElement', [['orderX', 'I', 'order', 3], ['orderY', 'I', 'order', 3], ['kernelMatrix', 'NL'], ['divisor', 'N', 'divisor', 1], ['bias', 'N'], ['targetX', 'I'], ['targetY', 'I'], ['preserveAlpha', 'B'], ['kernelUnitLengthX', 'N', 'kernelUnitLength'], ['kernelUnitLengthY', 'N', 'kernelUnitLength']]);
reflect('SVGFEDiffuseLightingElement', [['surfaceScale', 'N', 'surfaceScale', 1], ['diffuseConstant', 'N', 'diffuseConstant', 1], ['kernelUnitLengthX', 'N', 'kernelUnitLength'], ['kernelUnitLengthY', 'N', 'kernelUnitLength']]);
reflect('SVGFESpecularLightingElement', [['surfaceScale', 'N', 'surfaceScale', 1], ['specularConstant', 'N', 'specularConstant', 1], ['specularExponent', 'N', 'specularExponent', 1], ['kernelUnitLengthX', 'N', 'kernelUnitLength'], ['kernelUnitLengthY', 'N', 'kernelUnitLength']]);
reflect('SVGFEMorphologyElement', [['radiusX', 'N', 'radius'], ['radiusY', 'N', 'radius']]);
reflect('SVGFEDistantLightElement', [['azimuth', 'N'], ['elevation', 'N']]);
reflect('SVGFEPointLightElement', [['x', 'N'], ['y', 'N'], ['z', 'N']]);
reflect('SVGFESpotLightElement', [['x', 'N'], ['y', 'N'], ['z', 'N'], ['pointsAtX', 'N'], ['pointsAtY', 'N'], ['pointsAtZ', 'N'], ['specularExponent', 'N', 'specularExponent', 1], ['limitingConeAngle', 'N']]);
['SVGFEFuncRElement', 'SVGFEFuncGElement', 'SVGFEFuncBElement', 'SVGFEFuncAElement', 'SVGComponentTransferFunctionElement'].forEach(function (n) {
    reflect(n, [['tableValues', 'NL'], ['slope', 'N', 'slope', 1], ['intercept', 'N'], ['amplitude', 'N', 'amplitude', 1], ['exponent', 'N', 'exponent', 1], ['offset', 'N']]);
});
reflect('SVGGraphicsElement', [['transform', 'TL', 'transform']]);
reflect('SVGGradientElement', [['gradientTransform', 'TL', 'gradientTransform']]);
reflect('SVGPatternElement', [['patternTransform', 'TL', 'patternTransform']]);
['SVGGraphicsElement', 'SVGAnimationElement'].forEach(function (n) {
    reflect(n, [['requiredExtensions', 'SL'], ['systemLanguage', 'SL']]);
});
/* (two-number attributes, <number-optional-number>: one number or two, separated by white space and/or a comma; anything
 * else, both the initial value) */
var pairNum = /^[+-]?(?:\d+(?:\.\d+)?|\.\d+)(?:[eE][+-]?\d+)?$/;
var pairOf = function (raw, int_) {
    var t = String(raw === null || raw === undefined ? '' : raw).replace(/^[\t\n\f\r ]+|[\t\n\f\r ]+$/g, '');
    var parts = t === '' ? [] : t.split(/[\t\n\f\r ]*,[\t\n\f\r ]*|[\t\n\f\r ]+/);
    if (!parts.length || parts.length > 2 || !parts.every(function (x) { return pairNum.test(x) && (!int_ || /^[+-]?\d+$/.test(x)); })) return null;
    var n = parts.map(Number);
    return n.length === 1 ? [n[0], n[0], false] : [n[0], n[1], true];
};
[['SVGFEGaussianBlurElement', 'stdDeviation', 0], ['SVGFETurbulenceElement', 'baseFrequency', 0], ['SVGFEMorphologyElement', 'radius', 0],
 ['SVGFEConvolveMatrixElement', 'order', 3], ['SVGFEConvolveMatrixElement', 'kernelUnitLength', 0], ['SVGFEDropShadowElement', 'stdDeviation', 2]].forEach(function (p) {
    var C = global[p[0]];
    if (!C) return;
    var int_ = p[1] === 'order';
    [0, 1].forEach(function (which) {
        var prop = p[1] + (which ? 'Y' : 'X');
        if (!Object.getOwnPropertyDescriptor(C.prototype, prop)) return;
        getter(C.prototype, prop, function () {
            var el = this;
            return cached(el, 'pair' + prop, function () {
                return make(int_ ? SAI : SAN, { read: function (an) {
                    var v = pairOf(an ? animGet(el, p[1]) : el.getAttribute(p[1]), int_);
                    return v ? v[which] : p[2];
                }, write: function (x) {
                    var v = pairOf(el.getAttribute(p[1]), int_) || [p[2], p[2], false];
                    var nx = which ? v[0] : Number(x), ny = which ? Number(x) : v[1];
                    el.setAttribute(p[1], nx === ny && !(which && v[2]) ? fmt(nx) : fmt(nx) + ' ' + fmt(ny));
                } });
            });
        });
    });
});


/* ================================================================ enumerations */
var SAE = animated('SVGAnimatedEnumeration', {
    baseVal: [function () { return st(this).read(); }, function (v) {
        var s = st(this);
        var n = Number(v);
        if (!isFinite(n)) n = 0;
        n = (Math.trunc(n) % 65536 + 65536) % 65536;
        if (!(n > 0 && n < s.words.length && s.words[n])) throw TE("Failed to set the 'baseVal' property on 'SVGAnimatedEnumeration': The enumeration value provided (" + n + ') is invalid.');
        s.write(n);
    }],
    animVal: [function () { return st(this).read(true); }] });
function consts(C, names) {
    if (!C) return;
    names.forEach(function (k, i) {
        if (!k) return;
        try { Object.defineProperty(C, k, { value: i, enumerable: true }); } catch (e) { }
        try { Object.defineProperty(C.prototype, k, { value: i, enumerable: true }); } catch (e) { }
    });
}
var SVGUnitTypes = iface('SVGUnitTypes', illegal('SVGUnitTypes'));
consts(SVGUnitTypes, ['SVG_UNIT_TYPE_UNKNOWN', 'SVG_UNIT_TYPE_USERSPACEONUSE', 'SVG_UNIT_TYPE_OBJECTBOUNDINGBOX']);
var UNITS = ['', 'userSpaceOnUse', 'objectBoundingBox'];
var ENUMS = [
    ['SVGClipPathElement', 'clipPathUnits', 'clipPathUnits', UNITS, 1],
    ['SVGMaskElement', 'maskUnits', 'maskUnits', UNITS, 2],
    ['SVGMaskElement', 'maskContentUnits', 'maskContentUnits', UNITS, 1],
    ['SVGPatternElement', 'patternUnits', 'patternUnits', UNITS, 2],
    ['SVGPatternElement', 'patternContentUnits', 'patternContentUnits', UNITS, 1],
    ['SVGFilterElement', 'filterUnits', 'filterUnits', UNITS, 2],
    ['SVGFilterElement', 'primitiveUnits', 'primitiveUnits', UNITS, 1],
    ['SVGGradientElement', 'gradientUnits', 'gradientUnits', UNITS, 2],
    ['SVGGradientElement', 'spreadMethod', 'spreadMethod', ['', 'pad', 'reflect', 'repeat'], 1,
        ['SVG_SPREADMETHOD_UNKNOWN', 'SVG_SPREADMETHOD_PAD', 'SVG_SPREADMETHOD_REFLECT', 'SVG_SPREADMETHOD_REPEAT']],
    ['SVGMarkerElement', 'markerUnits', 'markerUnits', ['', 'userSpaceOnUse', 'strokeWidth'], 2,
        ['SVG_MARKERUNITS_UNKNOWN', 'SVG_MARKERUNITS_USERSPACEONUSE', 'SVG_MARKERUNITS_STROKEWIDTH']],
    ['SVGMarkerElement', 'orientType', 'orient', ['', 'auto', '', 'auto-start-reverse'], 2,
        ['SVG_MARKER_ORIENT_UNKNOWN', 'SVG_MARKER_ORIENT_AUTO', 'SVG_MARKER_ORIENT_ANGLE', 'SVG_MARKER_ORIENT_AUTO_START_REVERSE']],
    ['SVGTextPathElement', 'side', 'side', ['', 'left', 'right'], 1,
        ['TEXTPATH_SIDETYPE_UNKNOWN', 'TEXTPATH_SIDETYPE_LEFT', 'TEXTPATH_SIDETYPE_RIGHT']],
    ['SVGTextContentElement', 'lengthAdjust', 'lengthAdjust', ['', 'spacing', 'spacingAndGlyphs'], 1,
        ['LENGTHADJUST_UNKNOWN', 'LENGTHADJUST_SPACING', 'LENGTHADJUST_SPACINGANDGLYPHS']],
    ['SVGTextPathElement', 'method', 'method', ['', 'align', 'stretch'], 1,
        ['TEXTPATH_METHODTYPE_UNKNOWN', 'TEXTPATH_METHODTYPE_ALIGN', 'TEXTPATH_METHODTYPE_STRETCH']],
    ['SVGTextPathElement', 'spacing', 'spacing', ['', 'auto', 'exact'], 2,
        ['TEXTPATH_SPACINGTYPE_UNKNOWN', 'TEXTPATH_SPACINGTYPE_AUTO', 'TEXTPATH_SPACINGTYPE_EXACT']],
    ['SVGComponentTransferFunctionElement', 'type', 'type', ['', 'identity', 'table', 'discrete', 'linear', 'gamma'], 1,
        ['SVG_FECOMPONENTTRANSFER_TYPE_UNKNOWN', 'SVG_FECOMPONENTTRANSFER_TYPE_IDENTITY', 'SVG_FECOMPONENTTRANSFER_TYPE_TABLE',
         'SVG_FECOMPONENTTRANSFER_TYPE_DISCRETE', 'SVG_FECOMPONENTTRANSFER_TYPE_LINEAR', 'SVG_FECOMPONENTTRANSFER_TYPE_GAMMA']],
    ['SVGFEBlendElement', 'mode', 'mode', ['', 'normal', 'multiply', 'screen', 'darken', 'lighten', 'overlay', 'color-dodge', 'color-burn',
        'hard-light', 'soft-light', 'difference', 'exclusion', 'hue', 'saturation', 'color', 'luminosity'], 1,
        ['SVG_FEBLEND_MODE_UNKNOWN', 'SVG_FEBLEND_MODE_NORMAL', 'SVG_FEBLEND_MODE_MULTIPLY', 'SVG_FEBLEND_MODE_SCREEN', 'SVG_FEBLEND_MODE_DARKEN',
         'SVG_FEBLEND_MODE_LIGHTEN', 'SVG_FEBLEND_MODE_OVERLAY', 'SVG_FEBLEND_MODE_COLOR_DODGE', 'SVG_FEBLEND_MODE_COLOR_BURN',
         'SVG_FEBLEND_MODE_HARD_LIGHT', 'SVG_FEBLEND_MODE_SOFT_LIGHT', 'SVG_FEBLEND_MODE_DIFFERENCE', 'SVG_FEBLEND_MODE_EXCLUSION',
         'SVG_FEBLEND_MODE_HUE', 'SVG_FEBLEND_MODE_SATURATION', 'SVG_FEBLEND_MODE_COLOR', 'SVG_FEBLEND_MODE_LUMINOSITY']],
    ['SVGFEColorMatrixElement', 'type', 'type', ['', 'matrix', 'saturate', 'hueRotate', 'luminanceToAlpha'], 1,
        ['SVG_FECOLORMATRIX_TYPE_UNKNOWN', 'SVG_FECOLORMATRIX_TYPE_MATRIX', 'SVG_FECOLORMATRIX_TYPE_SATURATE', 'SVG_FECOLORMATRIX_TYPE_HUEROTATE',
         'SVG_FECOLORMATRIX_TYPE_LUMINANCETOALPHA']],
    ['SVGFECompositeElement', 'operator', 'operator', ['', 'over', 'in', 'out', 'atop', 'xor', 'arithmetic', 'lighter'], 1,
        ['SVG_FECOMPOSITE_OPERATOR_UNKNOWN', 'SVG_FECOMPOSITE_OPERATOR_OVER', 'SVG_FECOMPOSITE_OPERATOR_IN', 'SVG_FECOMPOSITE_OPERATOR_OUT',
         'SVG_FECOMPOSITE_OPERATOR_ATOP', 'SVG_FECOMPOSITE_OPERATOR_XOR', 'SVG_FECOMPOSITE_OPERATOR_ARITHMETIC']],
    ['SVGFEConvolveMatrixElement', 'edgeMode', 'edgeMode', ['', 'duplicate', 'wrap', 'none'], 1,
        ['SVG_EDGEMODE_UNKNOWN', 'SVG_EDGEMODE_DUPLICATE', 'SVG_EDGEMODE_WRAP', 'SVG_EDGEMODE_NONE']],
    ['SVGFEGaussianBlurElement', 'edgeMode', 'edgeMode', ['', 'duplicate', 'wrap', 'none'], 3,
        ['SVG_EDGEMODE_UNKNOWN', 'SVG_EDGEMODE_DUPLICATE', 'SVG_EDGEMODE_WRAP', 'SVG_EDGEMODE_NONE']],
    ['SVGFEDisplacementMapElement', 'xChannelSelector', 'xChannelSelector', ['', 'R', 'G', 'B', 'A'], 4,
        ['SVG_CHANNEL_UNKNOWN', 'SVG_CHANNEL_R', 'SVG_CHANNEL_G', 'SVG_CHANNEL_B', 'SVG_CHANNEL_A']],
    ['SVGFEDisplacementMapElement', 'yChannelSelector', 'yChannelSelector', ['', 'R', 'G', 'B', 'A'], 4],
    ['SVGFEMorphologyElement', 'operator', 'operator', ['', 'erode', 'dilate'], 1,
        ['SVG_MORPHOLOGY_OPERATOR_UNKNOWN', 'SVG_MORPHOLOGY_OPERATOR_ERODE', 'SVG_MORPHOLOGY_OPERATOR_DILATE']],
    ['SVGFETurbulenceElement', 'type', 'type', ['', 'fractalNoise', 'turbulence'], 2,
        ['SVG_TURBULENCE_TYPE_UNKNOWN', 'SVG_TURBULENCE_TYPE_FRACTALNOISE', 'SVG_TURBULENCE_TYPE_TURBULENCE']],
    ['SVGFETurbulenceElement', 'stitchTiles', 'stitchTiles', ['', 'stitch', 'noStitch'], 2,
        ['SVG_STITCHTYPE_UNKNOWN', 'SVG_STITCHTYPE_STITCH', 'SVG_STITCHTYPE_NOSTITCH']]
];
ENUMS.forEach(function (e) {
    var C = global[e[0]];
    if (typeof C !== 'function' || !C.prototype) return;
    if (e[5]) consts(C, e[5]);
    var prop = e[1], attr = e[2], words = e[3], dflt = e[4];
    getter(C.prototype, prop, function () {
        if (!(this instanceof C)) throw TE('Illegal invocation');
        var el = this;
        return cached(el, 'E' + prop, function () {
            return make(SAE, { words: words,
                read: function (an) {
                    var v = an ? animGet(el, attr) : el.getAttribute(attr);
                    if (v === null) return dflt;
                    if (prop === 'orientType') {
                        if (v === 'auto') return 1;
                        if (v === 'auto-start-reverse') return 0;
                        return parseAngle(v) ? 2 : dflt;
                    }
                    var k = words.indexOf(v);
                    return k > 0 ? k : dflt;
                },
                write: function (n) {
                    if (prop === 'orientType') { el.setAttribute('orient', n === 1 ? 'auto' : '0'); return; }
                    el.setAttribute(attr, words[n]);
                } });
        });
    });
});

/* ================================================================ hit testing (SVG 2 interact.html#PointerEventsProperty) */
/* (the shapes in an inline <svg>: what is under a point, by their geometry, transforms and pointer-events; for
 * elementFromPoint when its answer is the <svg> or something in it) */
var SVGNS = 'http://www.w3.org/2000/svg';
function num(el, a, dflt) { var v = parseLength(el.getAttribute(a)); return v ? v.num * unitFactor({ el: el, dir: 'other', css: v.css }, v.unit) : dflt; }
function mul(a, b) { return [a[0] * b[0] + a[2] * b[1], a[1] * b[0] + a[3] * b[1], a[0] * b[2] + a[2] * b[3], a[1] * b[2] + a[3] * b[3], a[0] * b[4] + a[2] * b[5] + a[4], a[1] * b[4] + a[3] * b[5] + a[5]]; }
function inv(m) {
    var d = m[0] * m[3] - m[1] * m[2];
    if (!d) return null;
    return [m[3] / d, -m[1] / d, -m[2] / d, m[0] / d, (m[2] * m[5] - m[3] * m[4]) / d, (m[1] * m[4] - m[0] * m[5]) / d];
}
function transformOf(el) {
    var src = el.getAttribute('transform'), m = [1, 0, 0, 1, 0, 0];
    if (!src) return m;
    var re = /([a-zA-Z]+)\s*\(([^)]*)\)/g, t;
    while ((t = re.exec(src))) {
        var a = t[2].split(/[\s,]+/).filter(function (x) { return x !== ''; }).map(Number), k = t[1];
        var f = [1, 0, 0, 1, 0, 0];
        if (k === 'translate') f = [1, 0, 0, 1, a[0] || 0, a[1] || 0];
        else if (k === 'scale') f = [a[0], 0, 0, a.length > 1 ? a[1] : a[0], 0, 0];
        else if (k === 'matrix' && a.length === 6) f = a;
        else if (k === 'rotate') {
            var r = (a[0] || 0) * Math.PI / 180, c = Math.cos(r), s = Math.sin(r);
            f = [c, s, -s, c, 0, 0];
            if (a.length === 3) f = mul(mul([1, 0, 0, 1, a[1], a[2]], f), [1, 0, 0, 1, -a[1], -a[2]]);
        } else if (k === 'skewX') f = [1, 0, Math.tan((a[0] || 0) * Math.PI / 180), 1, 0, 0];
        else if (k === 'skewY') f = [1, Math.tan((a[0] || 0) * Math.PI / 180), 0, 1, 0, 0];
        m = mul(m, f);
    }
    return m;
}
function svgRootCTM(svg) {
    var r = svg.getBoundingClientRect(), m = [1, 0, 0, 1, r.left, r.top];
    var vb = String(svg.getAttribute('viewBox') || '').trim().split(/[\s,]+/).map(Number);
    if (vb.length === 4 && vb.every(isFinite) && vb[2] > 0 && vb[3] > 0 && r.width > 0 && r.height > 0) {
        var sx = r.width / vb[2], sy = r.height / vb[3], s = Math.min(sx, sy);
        m = mul(m, [s, 0, 0, s, (r.width - vb[2] * s) / 2 - vb[0] * s, (r.height - vb[3] * s) / 2 - vb[1] * s]);
    }
    return m;
}
/* (a presentation attribute set on the element itself: what it says, over the computed value) */
function pres(el, cs, attr, prop) { var v = el.getAttribute(attr); if (v !== null && v.trim() !== '' && v.trim() !== 'inherit') return v.trim(); return cs[prop]; }
function pointerArea(el, cs, area) {
    var pe = pres(el, cs, 'pointer-events', 'pointerEvents') || 'auto', vis = pres(el, cs, 'visibility', 'visibility') === 'visible';
    var paint = area === 'fill' ? pres(el, cs, 'fill', 'fill') : pres(el, cs, 'stroke', 'stroke'), painted = paint && paint !== 'none';
    switch (pe) {
    case 'none': return false;
    case 'auto': case 'visiblePainted': case 'visiblepainted': return vis && painted;
    case 'visibleFill': case 'visiblefill': return vis && area === 'fill';
    case 'visibleStroke': case 'visiblestroke': return vis && area === 'stroke';
    case 'visible': return vis;
    case 'painted': return painted;
    case 'fill': return area === 'fill';
    case 'stroke': return area === 'stroke';
    case 'all': return true;
    }
    return vis && painted;
}
function shapeHit(el, p) {
    var cs = global.getComputedStyle(el), sw = parseFloat(pres(el, cs, 'stroke-width', 'strokeWidth'));
    if (!(sw >= 0)) sw = 1;
    var h = sw / 2, ln = el.localName, inFill = false, inStroke = false;
    if (ln === 'rect') {
        var x = num(el, 'x', 0), y = num(el, 'y', 0), w = num(el, 'width', 0), ht = num(el, 'height', 0);
        if (w <= 0 || ht <= 0) return false;
        inFill = p.x >= x && p.x <= x + w && p.y >= y && p.y <= y + ht;
        var outer = p.x >= x - h && p.x <= x + w + h && p.y >= y - h && p.y <= y + ht + h;
        var inner = p.x > x + h && p.x < x + w - h && p.y > y + h && p.y < y + ht - h;
        inStroke = outer && !inner;
    } else if (ln === 'circle' || ln === 'ellipse') {
        var cx = num(el, 'cx', 0), cy = num(el, 'cy', 0), rx = ln === 'circle' ? num(el, 'r', 0) : num(el, 'rx', 0), ry = ln === 'circle' ? rx : num(el, 'ry', 0);
        if (rx <= 0 || ry <= 0) return false;
        var dx = p.x - cx, dy = p.y - cy;
        inFill = (dx * dx) / (rx * rx) + (dy * dy) / (ry * ry) <= 1;
        var ox = rx + h, oy = ry + h, ix = rx - h, iy = ry - h;
        inStroke = (dx * dx) / (ox * ox) + (dy * dy) / (oy * oy) <= 1 && !(ix > 0 && iy > 0 && (dx * dx) / (ix * ix) + (dy * dy) / (iy * iy) < 1);
    } else if (ln === 'line') {
        var x1 = num(el, 'x1', 0), y1 = num(el, 'y1', 0), x2 = num(el, 'x2', 0), y2 = num(el, 'y2', 0);
        var vx = x2 - x1, vy = y2 - y1, L = vx * vx + vy * vy, t = L ? ((p.x - x1) * vx + (p.y - y1) * vy) / L : 0;
        t = Math.max(0, Math.min(1, t));
        var qx = x1 + t * vx - p.x, qy = y1 + t * vy - p.y;
        inStroke = qx * qx + qy * qy <= h * h;
    } else if (ln === 'text') {
        var up = function (attr, prop) { for (var n = el; n && n.nodeType === 1; n = n.parentElement) { var v = n.getAttribute(attr); if (v !== null && v.trim() !== '' && v.trim() !== 'inherit') return v.trim(); if (n.localName === 'svg') break; } return cs[prop]; };
        var fs = parseFloat(up('font-size', 'fontSize')) || 16, tx = num(el, 'x', 0), ty = num(el, 'y', 0), str = el.textContent || '';
        var ahem = /ahem/i.test(up('font-family', 'fontFamily') || ''), cw = ahem ? fs : fs * 0.6;
        var top = ty - (ahem ? 0.8 : 0.9) * fs, bot = ty + (ahem ? 0.2 : 0.25) * fs;
        inFill = inStroke = str.length > 0 && p.x >= tx && p.x <= tx + cw * str.length && p.y >= top && p.y <= bot;
    } else return undefined;
    return (inFill && pointerArea(el, cs, 'fill')) || (inStroke && pointerArea(el, cs, 'stroke'));
}
function svgHitIn(node, ctm, cx, cy, best) {
    for (var c = node.firstElementChild; c; c = c.nextElementSibling) {
        if (c.namespaceURI !== SVGNS) continue;
        var ln = c.localName;
        if (/^(defs|clipPath|mask|marker|pattern|symbol|linearGradient|radialGradient|filter|style|script|title|desc|metadata)$/.test(ln)) continue;
        var cs;
        try { cs = global.getComputedStyle(c); } catch (e) { continue; }
        if (cs.display === 'none') continue;
        var m = mul(ctm, transformOf(c));
        if (ln === 'g' || ln === 'a' || ln === 'switch') { best = svgHitIn(c, m, cx, cy, best); continue; }
        if (ln === 'svg') { best = svgHitIn(c, mul(m, [1, 0, 0, 1, num(c, 'x', 0), num(c, 'y', 0)]), cx, cy, best); continue; }
        var im = inv(m);
        if (!im) continue;
        var p = { x: im[0] * cx + im[2] * cy + im[4], y: im[1] * cx + im[3] * cy + im[5] };
        var hit = shapeHit(c, p);
        if (hit === undefined) { if (best.unknown === undefined) best.unknown = true; continue; }
        if (hit) best.el = c;
    }
    return best;
}
function svgElementFromPoint(e, x, y) {
    if (!e || e.namespaceURI !== SVGNS) return e;
    var root = e;
    while (root.parentElement && root.parentElement.namespaceURI === SVGNS) root = root.parentElement;
    if (root.localName !== 'svg') return e;
    var best = svgHitIn(root, svgRootCTM(root), x, y, { el: null });
    if (best.el) return best.el;
    if (best.unknown) return e;
    return root;
}
(function () {
    var DP = global.Document && global.Document.prototype;
    if (!DP || typeof DP.elementFromPoint !== 'function') return;
    var nEFP = DP.elementFromPoint;
    define(DP, 'elementFromPoint', Object.defineProperty(function elementFromPoint(x, y) {
        var e = nEFP.apply(this, arguments);
        try { return svgElementFromPoint(e, Number(x), Number(y)); } catch (err) { return e; }
    }, 'length', { value: 2 }));

/* ---- SVG path data API (SVG Paths: getPathData / setPathData / getPathSegmentAtLength on SVGPathElement) ---- */
(function () {
    var PE = global.SVGPathElement && global.SVGPathElement.prototype;
    if (!PE || PE.getPathData) return;
    var COUNTS = { M: 2, L: 2, H: 1, V: 1, C: 6, S: 4, Q: 4, T: 2, A: 7, Z: 0 };
    /* (the d grammar, valid prefix: the segments up to the first error, implicit repeats made explicit) */
    var parse = function (d) {
        var out = [], i = 0, n = d.length;
        var ws = function () { while (i < n && /[\x20\x09\x0a\x0c\x0d]/.test(d[i])) i++; };
        var comma = function () { ws(); if (d[i] === ',') { i++; ws(); } };
        var num = function () {
            var m = /^[+-]?(\d+\.?\d*|\.\d+)([eE][+-]?\d+)?/.exec(d.slice(i));
            if (!m) return null;
            i += m[0].length;
            return parseFloat(m[0]);
        };
        var flag = function () { if (d[i] === '0' || d[i] === '1') return +d[i++]; return null; };
        var cmd = null, first = true;
        ws();
        while (i < n) {
            var c = d[i];
            if (/[MmLlHhVvCcSsQqTtAaZz]/.test(c)) { cmd = c; i++; }
            else if (cmd === null || cmd === 'Z' || cmd === 'z') break;
            else if (!/[0-9.+-]/.test(c)) break;
            if (first && cmd !== 'M' && cmd !== 'm') break;
            first = false;
            var U = cmd.toUpperCase(), k = COUNTS[U], vals = [];
            ws();
            var ok = true;
            for (var j = 0; j < k; j++) {
                var v = U === 'A' && (j === 3 || j === 4) ? flag() : num();
                if (v === null) { ok = false; break; }
                vals.push(v);
                if (j < k - 1) comma();
            }
            if (!ok) break;
            out.push({ type: cmd, values: vals });
            if (U === 'Z') { ws(); continue; }
            /* (after a moveto, further pairs are linetos) */
            if (cmd === 'M') cmd = 'L'; else if (cmd === 'm') cmd = 'l';
            comma();
            ws();
        }
        return out;
    };
    var seg = function (t, v) {
        var o = { type: t, values: v };
        return o;
    };
    /* (absolute M, L, C, Z: what normalize asks for; arcs as cubics) */
    var arcToCubics = function (x1, y1, rx, ry, phi, fa, fs, x2, y2) {
        if (x1 === x2 && y1 === y2) return [];
        rx = Math.abs(rx); ry = Math.abs(ry);
        if (!rx || !ry) return [[x1, y1, x2, y2, x2, y2]];
        var r = phi * Math.PI / 180, cs = Math.cos(r), sn = Math.sin(r);
        var dx = (x1 - x2) / 2, dy = (y1 - y2) / 2;
        var xp = cs * dx + sn * dy, yp = -sn * dx + cs * dy;
        var lam = xp * xp / (rx * rx) + yp * yp / (ry * ry);
        if (lam > 1) { var sl = Math.sqrt(lam); rx *= sl; ry *= sl; }
        var num = rx * rx * ry * ry - rx * rx * yp * yp - ry * ry * xp * xp, den = rx * rx * yp * yp + ry * ry * xp * xp;
        var co = Math.sqrt(Math.max(0, num / den)) * (fa === fs ? -1 : 1);
        var cxp = co * rx * yp / ry, cyp = -co * ry * xp / rx;
        var cx = cs * cxp - sn * cyp + (x1 + x2) / 2, cy = sn * cxp + cs * cyp + (y1 + y2) / 2;
        var ang = function (ux, uy, vx, vy) { var a = Math.atan2(ux * vy - uy * vx, ux * vx + uy * vy); return a; };
        var t1 = ang(1, 0, (xp - cxp) / rx, (yp - cyp) / ry), dt = ang((xp - cxp) / rx, (yp - cyp) / ry, (-xp - cxp) / rx, (-yp - cyp) / ry);
        if (!fs && dt > 0) dt -= 2 * Math.PI; else if (fs && dt < 0) dt += 2 * Math.PI;
        var segs = Math.ceil(Math.abs(dt) / (Math.PI / 2)), out = [], da = dt / segs, kk = 4 / 3 * Math.tan(da / 4);
        var pt = function (t) { return [cx + rx * Math.cos(t) * cs - ry * Math.sin(t) * sn, cy + rx * Math.cos(t) * sn + ry * Math.sin(t) * cs]; };
        var dv = function (t) { return [-rx * Math.sin(t) * cs - ry * Math.cos(t) * sn, -rx * Math.sin(t) * sn + ry * Math.cos(t) * cs]; };
        for (var q = 0; q < segs; q++) {
            var a0 = t1 + q * da, a1 = a0 + da, p0 = pt(a0), p1 = pt(a1), d0 = dv(a0), d1 = dv(a1);
            out.push([p0[0] + kk * d0[0], p0[1] + kk * d0[1], p1[0] - kk * d1[0], p1[1] - kk * d1[1], q === segs - 1 ? x2 : p1[0], q === segs - 1 ? y2 : p1[1]]);
        }
        return out;
    };
    /* (each original segment as absolute pieces: [kind, start point, values]) */
    var absolute = function (list) {
        var cx = 0, cy = 0, sx = 0, sy = 0, pc = null, pq = null, out = [];
        list.forEach(function (s, idx) {
            var t = s.type, U = t.toUpperCase(), rel = t !== U && !(idx === 0 && U === 'M'), v = s.values.slice(), pieces = [];
            var ax = function (x) { return rel ? cx + x : x; }, ay = function (y) { return rel ? cy + y : y; };
            var x0 = cx, y0 = cy, nc = null, nq = null;
            switch (U) {
            case 'M': cx = ax(v[0]); cy = ay(v[1]); sx = cx; sy = cy; pieces.push(['M', cx, cy]); break;
            case 'L': cx = ax(v[0]); cy = ay(v[1]); pieces.push(['L', cx, cy]); break;
            case 'H': cx = rel ? cx + v[0] : v[0]; pieces.push(['L', cx, cy]); break;
            case 'V': cy = rel ? cy + v[0] : v[0]; pieces.push(['L', cx, cy]); break;
            case 'C': {
                var c1x = ax(v[0]), c1y = ay(v[1]), c2x = ax(v[2]), c2y = ay(v[3]); cx = ax(v[4]); cy = ay(v[5]);
                pieces.push(['C', c1x, c1y, c2x, c2y, cx, cy]); nc = [c2x, c2y]; break;
            }
            case 'S': {
                var r1x = pc ? 2 * x0 - pc[0] : x0, r1y = pc ? 2 * y0 - pc[1] : y0, s2x = ax(v[0]), s2y = ay(v[1]); cx = ax(v[2]); cy = ay(v[3]);
                pieces.push(['C', r1x, r1y, s2x, s2y, cx, cy]); nc = [s2x, s2y]; break;
            }
            case 'Q': {
                var qx = ax(v[0]), qy = ay(v[1]); cx = ax(v[2]); cy = ay(v[3]);
                pieces.push(['C', x0 + 2 / 3 * (qx - x0), y0 + 2 / 3 * (qy - y0), cx + 2 / 3 * (qx - cx), cy + 2 / 3 * (qy - cy), cx, cy]); nq = [qx, qy]; break;
            }
            case 'T': {
                var tqx = pq ? 2 * x0 - pq[0] : x0, tqy = pq ? 2 * y0 - pq[1] : y0; cx = ax(v[0]); cy = ay(v[1]);
                pieces.push(['C', x0 + 2 / 3 * (tqx - x0), y0 + 2 / 3 * (tqy - y0), cx + 2 / 3 * (tqx - cx), cy + 2 / 3 * (tqy - cy), cx, cy]); nq = [tqx, tqy]; break;
            }
            case 'A': {
                var ex = ax(v[5]), ey = ay(v[6]);
                arcToCubics(x0, y0, v[0], v[1], v[2], v[3], v[4], ex, ey).forEach(function (c) { pieces.push(['C'].concat(c)); });
                cx = ex; cy = ey; break;
            }
            case 'Z': cx = sx; cy = sy; pieces.push(['Z', sx, sy]); break;
            }
            pc = nc; pq = nq;
            out.push({ seg: s, x0: x0, y0: y0, pieces: pieces });
        });
        return out;
    };
    var lenOf = function (a) {
        var L = 0, x = a.x0, y = a.y0;
        a.pieces.forEach(function (p) {
            if (p[0] === 'M') { x = p[1]; y = p[2]; return; }
            if (p[0] === 'L' || p[0] === 'Z') { L += Math.hypot(p[1] - x, p[2] - y); x = p[1]; y = p[2]; return; }
            var px = x, py = y;
            for (var k = 1; k <= 64; k++) {
                var t = k / 64, u = 1 - t;
                var nx = u * u * u * x + 3 * u * u * t * p[1] + 3 * u * t * t * p[3] + t * t * t * p[5];
                var ny = u * u * u * y + 3 * u * u * t * p[2] + 3 * u * t * t * p[4] + t * t * t * p[6];
                L += Math.hypot(nx - px, ny - py); px = nx; py = ny;
            }
            x = p[5]; y = p[6];
        });
        return L;
    };
    var dOf = function (el) { var d = el.getAttribute('d'); return d === null ? '' : d; };
    var check = function (el) { if (!(el instanceof global.SVGPathElement)) throw new TypeError('Illegal invocation'); };
    Object.defineProperty(PE, 'getPathData', { configurable: true, enumerable: true, writable: true, value: function getPathData(settings) {
        check(this);
        var list = parse(dOf(this));
        if (!(settings && settings.normalize)) return list.map(function (s) { return seg(s.type, s.values); });
        var out = [];
        absolute(list).forEach(function (a) {
            a.pieces.forEach(function (p) {
                if (p[0] === 'Z') out.push(seg('Z', []));
                else out.push(seg(p[0], p.slice(1)));
            });
        });
        return out;
    } });
    Object.defineProperty(PE, 'setPathData', { configurable: true, enumerable: true, writable: true, value: function setPathData(pathData) {
        check(this);
        if (arguments.length < 1) throw new TypeError("Failed to execute 'setPathData' on 'SVGPathElement': 1 argument required, but only 0 present.");
        if (pathData === null || typeof pathData !== 'object' || typeof pathData[Symbol.iterator] !== 'function')
            throw new TypeError("Failed to execute 'setPathData' on 'SVGPathElement': The provided value cannot be converted to a sequence.");
        var parts = [], first = true;
        var items = Array.from(pathData, function (s) {
            if (s === null || typeof s !== 'object') throw new TypeError("Failed to execute 'setPathData': The provided value is not of type 'SVGPathSegment'.");
            var t = s.type, v = s.values;
            if (t === undefined) throw new TypeError("Failed to read the 'type' property from 'SVGPathSegment': Required member is undefined.");
            if (v === undefined || v === null || typeof v !== 'object' || typeof v[Symbol.iterator] !== 'function') throw new TypeError("Failed to read the 'values' property from 'SVGPathSegment': The provided value cannot be converted to a sequence.");
            return { type: String(t), values: Array.from(v, Number) };
        });
        for (var i = 0; i < items.length; i++) {
            var t = items[i].type, v = items[i].values, U = t.length === 1 ? t.toUpperCase() : '';
            if (!Object.prototype.hasOwnProperty.call(COUNTS, U) || v.length !== COUNTS[U] || v.some(function (x) { return !isFinite(x); })) break;
            if (first && U !== 'M') break;
            first = false;
            if (U === 'A') { v[3] = v[3] ? 1 : 0; v[4] = v[4] ? 1 : 0; }
            parts.push(U === 'Z' ? 'Z' : t + ' ' + v.map(function (x) { return String(x); }).join(' '));
        }
        if (!parts.length) this.removeAttribute('d'); else this.setAttribute('d', parts.join(' '));
    } });
    Object.defineProperty(PE, 'getPathSegmentAtLength', { configurable: true, enumerable: true, writable: true, value: function getPathSegmentAtLength(distance) {
        check(this);
        if (arguments.length < 1) throw new TypeError("Failed to execute 'getPathSegmentAtLength' on 'SVGPathElement': 1 argument required, but only 0 present.");
        var dist = Number(distance);
        if (!isFinite(dist)) throw new TypeError("Failed to execute 'getPathSegmentAtLength' on 'SVGPathElement': The provided float value is non-finite.");
        var list = parse(dOf(this));
        if (!list.length) return null;
        var abs = absolute(list), acc = 0, last = null;
        for (var i = 0; i < abs.length; i++) {
            var a = abs[i];
            if (a.seg.type.toUpperCase() === 'M') { if (dist <= 0 && i === 0) return seg(a.seg.type, a.seg.values.slice()); continue; }
            var L = lenOf(a);
            last = a;
            if (dist <= acc + L) return seg(a.seg.type, a.seg.values.slice());
            acc += L;
        }
        var e = last || abs[abs.length - 1];
        return seg(e.seg.type, e.seg.values.slice());
    } });
})();

})();
/* ---- SVGSVGElement's factories ---- */
var SVGP = global.SVGSVGElement && global.SVGSVGElement.prototype;
if (SVGP) {
    define(SVGP, 'createSVGNumber', function createSVGNumber() { svgBrand(this, 'createSVGNumber'); return make(SVGNumber, { num: 0, ro: false }); });
    define(SVGP, 'createSVGLength', function createSVGLength() { svgBrand(this, 'createSVGLength'); return newLength(null, 'other'); });
    define(SVGP, 'createSVGAngle', function createSVGAngle() { svgBrand(this, 'createSVGAngle'); return newAngle(); });
    var svgBrand = function (o, what) { if (!(o instanceof global.SVGSVGElement)) throw TE("Failed to execute '" + what + "' on 'SVGSVGElement': Illegal invocation"); };
    define(SVGP, 'createSVGTransform', function createSVGTransform() { svgBrand(this, 'createSVGTransform'); return newTransform(1, [1, 0, 0, 1, 0, 0]); });
    define(SVGP, 'createSVGTransformFromMatrix', function createSVGTransformFromMatrix() {
        svgBrand(this, 'createSVGTransformFromMatrix');
        return newTransform(1, matrixInit(arguments[0]));
    });
}
/* (an SVG element inside an svg, no CSS box of its own: getBoundingClientRect its bounding box
 * mapped to the viewport by its screen CTM, CSSOM View "the bounding box of the element") */
(function () {
    var EP = global.Element && global.Element.prototype, SGE = global.SVGGraphicsElement;
    if (!EP || typeof SGE !== 'function') return;
    var nBcr = EP.getBoundingClientRect, nRects = EP.getClientRects;
    if (typeof nBcr !== 'function') return;
    /* (not rendered: in a never-rendered container, or display none on it or an ancestor: no box, SVG 2 5.1) */
    var NONREND = { defs: 1, clipPath: 1, mask: 1, marker: 1, linearGradient: 1, radialGradient: 1, filter: 1, pattern: 1, symbol: 1 };
    var rendered = function (el) {
        for (var p = el; p && p.nodeType === 1; p = p.parentNode) {
            if (p !== el && p.namespaceURI === 'http://www.w3.org/2000/svg' && NONREND[p.localName]) return false;
            if (global.__cyberDisplayNone ? global.__cyberDisplayNone(p) : global.getComputedStyle(p).display === 'none') return false;
            if (global.SVGSVGElement && p instanceof global.SVGSVGElement && !p.ownerSVGElement) break;
        }
        return true;
    };
    /* (its bounding box and the matrix to the viewport: getBoxQuads' geometry, platform_api.js geoBox) */
    var svgGeom = function (el) {
        if (!(el instanceof SGE) || (global.SVGSVGElement && el instanceof global.SVGSVGElement) ||
            (global.SVGForeignObjectElement && el instanceof global.SVGForeignObjectElement) || !el.ownerSVGElement || !el.isConnected) return null;
        if (!rendered(el)) return null;
        var bb, m;
        try { bb = el.getBBox(); m = el.getScreenCTM(); } catch (e) { return null; }
        if (!bb || !m) return null;
        return { m: [m.a, m.b, m.c, m.d, m.e, m.f], x: bb.x, y: bb.y, w: bb.width, h: bb.height };
    };
    Object.defineProperty(global, '__cyberSvgGeom', { value: svgGeom, configurable: true });
    var svgRect = function (el) {
        var g = svgGeom(el);
        if (!g) return null;
        var m = { a: g.m[0], b: g.m[1], c: g.m[2], d: g.m[3], e: g.m[4], f: g.m[5] }, bb = { x: g.x, y: g.y, width: g.w, height: g.h };
        var xs = [], ys = [];
        [[bb.x, bb.y], [bb.x + bb.width, bb.y], [bb.x, bb.y + bb.height], [bb.x + bb.width, bb.y + bb.height]].forEach(function (p) {
            xs.push(m.a * p[0] + m.c * p[1] + m.e);
            ys.push(m.b * p[0] + m.d * p[1] + m.f);
        });
        var l = Math.min.apply(null, xs), t = Math.min.apply(null, ys);
        return new global.DOMRect(l, t, Math.max.apply(null, xs) - l, Math.max.apply(null, ys) - t);
    };
    var bcr = { getBoundingClientRect: function () { if (!(this instanceof global.Element)) throw TE("Failed to execute 'getBoundingClientRect' on 'Element': Illegal invocation"); var r = this instanceof SGE ? svgRect(this) : null; return r || nBcr.call(this); } }.getBoundingClientRect;
    define(EP, 'getBoundingClientRect', bcr);
})();
/* ================================================================ the rest of SVG 2's IDL (svg/idlharness) */
(function () {
    var G = global;
    var brand = function (C, self) { if (!(self instanceof C)) throw TE('Illegal invocation'); };
    /* ([Reflect] DOMString) */
    var str = function (C, k, attr) {
        if (typeof C !== 'function' || Object.prototype.hasOwnProperty.call(C.prototype, k)) return;
        attr = attr || k;
        getter(C.prototype, k, function () { brand(C, this); var v = this.getAttribute(attr); return v === null ? '' : v; },
               function (v) { brand(C, this); this.setAttribute(attr, String(v)); });
    };
    /* (crossOrigin, a CORS settings attribute; referrerPolicy, an enumerated one) */
    var cors = function (C) {
        if (typeof C !== 'function' || Object.prototype.hasOwnProperty.call(C.prototype, 'crossOrigin')) return;
        getter(C.prototype, 'crossOrigin', function () {
            brand(C, this);
            var v = this.getAttribute('crossorigin');
            return v === null ? null : v.toLowerCase() === 'use-credentials' ? 'use-credentials' : 'anonymous';
        }, function (v) { brand(C, this); if (v === null) this.removeAttribute('crossorigin'); else this.setAttribute('crossorigin', String(v)); });
    };
    var POL = ['no-referrer', 'no-referrer-when-downgrade', 'same-origin', 'origin', 'strict-origin', 'origin-when-cross-origin', 'strict-origin-when-cross-origin', 'unsafe-url'];
    var refpol = function (C) {
        if (typeof C !== 'function' || Object.prototype.hasOwnProperty.call(C.prototype, 'referrerPolicy')) return;
        getter(C.prototype, 'referrerPolicy', function () {
            brand(C, this);
            var v = (this.getAttribute('referrerpolicy') || '').toLowerCase();
            return POL.indexOf(v) >= 0 ? v : '';
        }, function (v) { brand(C, this); this.setAttribute('referrerpolicy', String(v)); });
    };
    var SE = G.SVGStyleElement;
    str(SE, 'type'); str(SE, 'media'); str(SE, 'title');
    if (typeof SE === 'function' && !Object.prototype.hasOwnProperty.call(SE.prototype, 'disabled'))
        getter(SE.prototype, 'disabled', function () { brand(SE, this); var s = this.sheet; return s ? !!s.disabled : false; },
               function (v) { brand(SE, this); var s = this.sheet; if (s) s.disabled = !!v; });
    str(G.SVGScriptElement, 'type'); cors(G.SVGScriptElement); refpol(G.SVGScriptElement);
    cors(G.SVGImageElement); refpol(G.SVGImageElement);
    str(G.SVGAElement, 'download'); str(G.SVGAElement, 'ping'); str(G.SVGAElement, 'rel');
    /* (SVGAElement's HyperlinkElementUtils, but href: its URL is its href attribute, else xlink:href; a part set changes
     * the URL, written back to the attribute it came from) */
    (function () {
        var AE = G.SVGAElement, XL = 'http://www.w3.org/1999/xlink';
        if (typeof AE !== 'function') return;
        var raw = function (el) {
            if (el.hasAttribute('href')) return { v: el.getAttribute('href'), ns: null };
            if (el.hasAttributeNS(XL, 'href')) return { v: el.getAttributeNS(XL, 'href'), ns: XL };
            return null;
        };
        var urlOf = function (el) {
            var r = raw(el);
            if (!r) return null;
            try { return new G.URL(r.v, el.ownerDocument ? el.ownerDocument.baseURI : G.document.baseURI); } catch (e) { return null; }
        };
        var put = function (el, u) {
            var r = raw(el);
            if (r && r.ns) el.setAttributeNS(XL, 'xlink:href', u.href); else el.setAttribute('href', u.href);
        };
        ['origin', 'protocol', 'username', 'password', 'host', 'hostname', 'port', 'pathname', 'search', 'hash'].forEach(function (k) {
            var gf = { [k]: function () {
                brand(AE, this);
                var u = urlOf(this);
                if (!u) return k === 'origin' ? '' : k === 'protocol' ? ':' : '';
                return u[k];
            } }[k];
            Object.defineProperty(gf, 'name', { value: 'get ' + k });
            var sf;
            if (k !== 'origin') {
                sf = { [k]: function (v) {
                    brand(AE, this);
                    var u = urlOf(this);
                    if (!u) return;
                    var before = u.href;
                    try { u[k] = String(v); } catch (e) { return; }
                    if (u.href !== before || k === 'hash' || k === 'search') put(this, u);
                } }[k];
                Object.defineProperty(sf, 'name', { value: 'set ' + k });
            }
            Object.defineProperty(AE.prototype, k, { configurable: true, enumerable: true, get: gf, set: sf });
        });
    })();
    if (typeof G.SVGAElement === 'function' && !Object.prototype.hasOwnProperty.call(G.SVGAElement.prototype, Symbol.toStringTag))
        Object.defineProperty(G.SVGAElement.prototype, Symbol.toStringTag, { value: 'SVGAElement', configurable: true });
    /* (SVGMarkerElement's orient, as its attribute, and its setters) */
    var ME = G.SVGMarkerElement;
    if (typeof ME === 'function') {
        str(ME, 'orient');
        if (!ME.prototype.setOrientToAuto) define(ME.prototype, 'setOrientToAuto', function setOrientToAuto() { brand(ME, this); this.setAttribute('orient', 'auto'); });
        if (!ME.prototype.setOrientToAngle) {
            define(ME.prototype, 'setOrientToAngle', function setOrientToAngle(angle) {
                brand(ME, this);
                if (arguments.length < 1) throw TE("Failed to execute 'setOrientToAngle' on 'SVGMarkerElement': 1 argument required, but only 0 present.");
                if (!(G.SVGAngle && angle instanceof G.SVGAngle)) throw TE("Failed to execute 'setOrientToAngle' on 'SVGMarkerElement': parameter 1 is not of type 'SVGAngle'.");
                this.setAttribute('orient', angle.valueAsString);
            });
        }
    }
    /* (SVGSVGElement's currentScale and currentTranslate, of the outermost svg; deselectAll) */
    var SV = G.SVGSVGElement;
    if (typeof SV === 'function') {
        var CS = Symbol('svgCurrentScale'), CT = Symbol('svgCurrentTranslate');
        if (!Object.prototype.hasOwnProperty.call(SV.prototype, 'currentScale'))
            getter(SV.prototype, 'currentScale', function () { brand(SV, this); return this[CS] === undefined ? 1 : this[CS]; },
                   function (v) { brand(SV, this); var n = Math.fround(Number(v)); if (!isFinite(n)) throw TE("Failed to set the 'currentScale' property on 'SVGSVGElement': The provided float value is non-finite."); Object.defineProperty(this, CS, { value: n, writable: true, configurable: true }); });
        if (!Object.prototype.hasOwnProperty.call(SV.prototype, 'currentTranslate'))
            getter(SV.prototype, 'currentTranslate', function () {
                brand(SV, this);
                if (!this[CT]) { var P = G.SVGPoint || G.DOMPoint; Object.defineProperty(this, CT, { value: P === G.DOMPoint || !P ? new G.DOMPoint(0, 0) : Reflect.construct(G.DOMPoint, [0, 0], P) }); }
                return this[CT];
            });
        if (!SV.prototype.deselectAll) define(SV.prototype, 'deselectAll', function deselectAll() { brand(SV, this); var s = G.getSelection && G.getSelection(); if (s) s.removeAllRanges(); });
    }
    /* (SVGSymbolElement: an SVGGraphicsElement, SVG 2) */
    var SY = G.SVGSymbolElement, GE = G.SVGGraphicsElement;
    if (typeof SY === 'function' && typeof GE === 'function' && Object.getPrototypeOf(SY.prototype) !== GE.prototype) {
        Object.setPrototypeOf(SY.prototype, GE.prototype);
        Object.setPrototypeOf(SY, GE);
    }
    /* (members that check what they are called on: SVGElement's ownerSVGElement and viewportElement, the timing
     * event handlers of SVGAnimationElement) */
    var guard = function (C, names) {
        if (typeof C !== 'function') return;
        names.forEach(function (k) {
            var d = Object.getOwnPropertyDescriptor(C.prototype, k);
            if (!d || !d.configurable || !d.get) return;
            var og = d.get, os = d.set;
            getter(C.prototype, k, function () { brand(C, this); return og.call(this); }, os ? function (v) { brand(C, this); return os.call(this, v); } : undefined);
        });
    };
    guard(G.SVGElement, ['ownerSVGElement', 'viewportElement']);
    guard(G.SVGAnimationElement, ['onbegin', 'onend', 'onrepeat']);
    /* (Document.rootElement: its document element when that is an svg) */
    var DP = G.Document && G.Document.prototype;
    if (DP && !Object.prototype.hasOwnProperty.call(DP, 'rootElement') && typeof SV === 'function')
        getter(DP, 'rootElement', function () { brand(G.Document, this); var d = this.documentElement; return d instanceof SV ? d : null; });
})();
/* ---- getComputedStyle of an SVG shape's width and height (SVG 2 geometry properties): resolved values, auto as 0, a
 * percentage of its viewport, never negative ---- */
(function () {
    var nGCS = global.getComputedStyle;
    if (typeof nGCS !== 'function') return;
    var GEO = /^(rect|image|foreignObject)$/;
    var vpOf = function (el, w) {
        var v = el.ownerSVGElement;
        if (!v) return 0;
        var r = v.getBoundingClientRect();
        return w ? r.width : r.height;
    };
    var resolve = function (el, prop, v) {
        if (v === 'auto') return '0px';
        if (!/%|calc\(/.test(v)) { var m0 = /^(-?[\d.]+(?:e[+-]?\d+)?)px$/i.exec(v); return m0 && Number(m0[1]) < 0 ? '0px' : v; }
        var body = v.replace(/^calc\((.*)\)$/, '$1'), vp = vpOf(el, prop === 'width'), sum = 0, sign = 1, ok = true;
        body.split(/\s+/).forEach(function (t) {
            if (!ok || !t) return;
            if (t === '+') { sign = 1; return; }
            if (t === '-') { sign = -1; return; }
            var m = /^(-?[\d.]+(?:e[+-]?\d+)?)(px|%)$/i.exec(t);
            if (!m) { ok = false; return; }
            sum += sign * Number(m[1]) * (m[2] === '%' ? vp / 100 : 1);
            sign = 1;
        });
        if (!ok) return v;
        return Math.max(0, Math.round(sum * 1000) / 1000) + 'px';
    };
    var w = { getComputedStyle: function (el, pseudo) {
        var cs = nGCS.apply(this, arguments);
        if (!el || el.namespaceURI !== 'http://www.w3.org/2000/svg' || !GEO.test(el.localName) || (pseudo !== undefined && pseudo !== null && pseudo !== '')) return cs;
        /* (an image with something to show: its auto is its natural size, the engine's) */
        if (el.localName === 'image' && (el.hasAttribute('href') || el.hasAttributeNS('http://www.w3.org/1999/xlink', 'href'))) return cs;
        return new Proxy(cs, {
            get: function (t, k) {
                if (k === 'width' || k === 'height') return resolve(el, k, t[k]);
                var v = Reflect.get(t, k, t);
                if (k === 'getPropertyValue' && typeof v === 'function') return function (p) { p = String(p); var r = v.call(t, p); return p === 'width' || p === 'height' ? resolve(el, p, r) : r; };
                return typeof v === 'function' ? v.bind(t) : v;
            }
        });
    } }.getComputedStyle;
    Object.defineProperty(w, 'length', { value: nGCS.length });
    Object.defineProperty(global, 'getComputedStyle', { value: w, writable: true, enumerable: true, configurable: true });
})();
})
