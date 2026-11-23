/*
 * idl_fixups.js - the last setup step of a realm: the interface objects the
 * engine made (natively or in JS) given WebIDL's property shapes (WebIDL
 * 3.7): the global's property for each not enumerable, the interface
 * object's prototype property not writable, enumerable or configurable, and
 * the prototype's constructor not enumerable.  Installed last by
 * platform_api_install (browser/platform_api.c), as fn(global, window).
 */
(function (global, win) {
'use strict';
/* (QuotaExceededError, WebIDL: a DOMException with the quota and the amount requested) */
(function () {
    var DE = global.DOMException;
    if (typeof DE !== 'function' || typeof global.QuotaExceededError === 'function') return;
    var st = new WeakMap();
    var num = function (v, k) {
        var n = Number(v);
        if (!isFinite(n)) throw new TypeError("Failed to construct 'QuotaExceededError': Failed to read the '" + k + "' property from 'QuotaExceededErrorOptions': The provided double value is non-finite.");
        if (n < 0) throw new RangeError("Failed to construct 'QuotaExceededError': The " + k + " must not be negative.");
        return n;
    };
    var QEE = function QuotaExceededError() {
        if (!new.target) throw new TypeError("Failed to construct 'QuotaExceededError': Please use the 'new' operator, this DOM object constructor cannot be called as a function.");
        var message = arguments.length > 0 && arguments[0] !== undefined ? String(arguments[0]) : '', options = arguments[1];
        if (options !== undefined && options !== null && typeof options !== 'object' && typeof options !== 'function')
            throw new TypeError("Failed to construct 'QuotaExceededError': The provided value is not of type 'QuotaExceededErrorOptions'.");
        var q = null, r = null;
        if (options) {
            var qv = options.quota, rv = options.requested;
            if (qv !== undefined) q = num(qv, 'quota');
            if (rv !== undefined) r = num(rv, 'requested');
        }
        if (q !== null && r !== null && r < q) throw new RangeError("Failed to construct 'QuotaExceededError': The requested amount must not be less than the quota.");
        var e = Reflect.construct(DE, [message, 'QuotaExceededError'], new.target);
        if (Object.getPrototypeOf(e) !== new.target.prototype) Object.setPrototypeOf(e, new.target.prototype);
        st.set(e, { quota: q, requested: r });
        return e;
    };
    Object.setPrototypeOf(QEE, DE);
    var P = Object.create(DE.prototype);
    Object.defineProperty(P, 'constructor', { value: QEE, writable: true, configurable: true });
    ['quota', 'requested'].forEach(function (k) {
        var g = { get: function () { var v = st.get(this); if (!v) throw new TypeError('Illegal invocation'); return v[k]; } }.get;
        Object.defineProperty(g, 'name', { value: 'get ' + k });
        Object.defineProperty(P, k, { get: g, enumerable: true, configurable: true });
    });
    Object.defineProperty(P, Symbol.toStringTag, { value: 'QuotaExceededError', configurable: true });
    Object.defineProperty(QEE, 'prototype', { value: P, writable: false, enumerable: false, configurable: false });
    Object.defineProperty(QEE, 'length', { value: 0, configurable: true });
    Object.defineProperty(global, 'QuotaExceededError', { value: QEE, writable: true, configurable: true, enumerable: false });
    /* (DOMException's own class string) */
    if (!Object.prototype.hasOwnProperty.call(DE.prototype, Symbol.toStringTag))
        try { Object.defineProperty(DE.prototype, Symbol.toStringTag, { value: 'DOMException', configurable: true }); } catch (e) { }
})();
var names = Object.getOwnPropertyNames(global);
for (var i = 0; i < names.length; i++) {
    var k = names[i];
    if (!/^[A-Z]/.test(k) || k.slice(0, 2) === '__') continue;
    var d = Object.getOwnPropertyDescriptor(global, k);
    if (!d || !('value' in d) || typeof d.value !== 'function') continue;
    var C = d.value, pd = Object.getOwnPropertyDescriptor(C, 'prototype');
    if (!pd || !('value' in pd) || pd.value === null || typeof pd.value !== 'object') continue;
    var P = pd.value, cd = Object.getOwnPropertyDescriptor(P, 'constructor');
    if (!cd || cd.value !== C) continue;
    try { if (d.enumerable && d.configurable) Object.defineProperty(global, k, { enumerable: false }); } catch (e) { }
    try { if (pd.configurable || pd.writable) Object.defineProperty(C, 'prototype', { writable: false, enumerable: false, configurable: false }); } catch (e) { }
    try { if (cd.enumerable && cd.configurable) Object.defineProperty(P, 'constructor', { enumerable: false }); } catch (e) { }
    /* (its [[Prototype]]: the interface object of its prototype's parent, as it is now, WebIDL 3.7.1; one a later script replaced (EventTarget) left behind otherwise) */
    var pp = Object.getPrototypeOf(P), pc = pp && pp !== Object.prototype ? pp.constructor : null;
    /* (not an ECMAScript one: DOMException's prototype inherits Error's, its interface object Function.prototype) */
    if (typeof pc === 'function' && pc.prototype === pp && pc !== C && Object.getPrototypeOf(C) !== pc && pc !== global.Error) {
        var pd2 = Object.getOwnPropertyDescriptor(global, pc.name);
        if (pd2 && pd2.value === pc) { try { Object.setPrototypeOf(C, pc); } catch (e) { } }
    }
}
/* (the members of interfaces the engine made in JS with object-literal accessors: their getters and setters named
 * "get x" / "set x" and enumerable, their operations enumerable, WebIDL 3.7.6 / 3.7.7; a function two members share
 * wrapped for the second) */
(function () {
var LIST = ['Blob', 'File', 'FileReader', 'FileList', 'Performance', 'PerformanceEntry', 'PerformanceObserver', 'PerformanceObserverEntryList',
            'PerformanceMark', 'PerformanceMeasure', 'PerformanceEventTiming', 'PerformancePaintTiming', 'PerformanceNavigationTiming',
            'PerformanceTiming', 'PerformanceNavigation', 'LargestContentfulPaint', 'LayoutShift', 'SourceBuffer', 'MediaSource', 'VTTCue',
            'WebSocket', 'CryptoKey', 'Crypto', 'ResizeObserver', 'IntersectionObserver', 'ScrollTimeline'];
var seen = new Set();
var named = function (f, n) {
    if (f.name === n) return f;
    if (seen.has(f)) {
        var g0 = f, w = { [n]: function () { return g0.apply(this, arguments); } }[n];
        Object.defineProperty(w, 'length', { value: g0.length, configurable: true });
        return w;
    }
    try { Object.defineProperty(f, 'name', { value: n, configurable: true }); } catch (e) { }
    return f;
};
LIST.forEach(function (k) {
    var d = Object.getOwnPropertyDescriptor(global, k);
    if (!d || typeof d.value !== 'function') return;
    var P = d.value.prototype;
    if (!P || typeof P !== 'object') return;
    Object.getOwnPropertyNames(P).forEach(function (n) {
        if (n === 'constructor' || n.slice(0, 2) === '__') return;
        var pd = Object.getOwnPropertyDescriptor(P, n);
        if (!pd || !pd.configurable) return;
        try {
            if (pd.get || pd.set) {
                var g = pd.get ? named(pd.get, 'get ' + n) : undefined, st = pd.set ? named(pd.set, 'set ' + n) : undefined;
                if (g) seen.add(g);
                if (st) seen.add(st);
                if (g !== pd.get || st !== pd.set || !pd.enumerable) Object.defineProperty(P, n, { get: g, set: st, enumerable: true, configurable: true });
            } else if (typeof pd.value === 'function' && !pd.enumerable) {
                Object.defineProperty(P, n, { value: pd.value, writable: pd.writable, enumerable: true, configurable: true });
            }
        } catch (e) { }
    });
});
})();
/* (operations whose length is their required arguments' count, WebIDL 3.7.7, where the engine's function has more) */
(function () {
var OPS = { Blob: { slice: 0 }, FileReader: { readAsText: 1 }, FileReaderSync: { readAsText: 1 }, SubtleCrypto: { supports: 2 },
            ReadableByteStreamController: { enqueue: 1 }, VideoFrame: { allocationSize: 0, copyTo: 1 }, ImageDecoder: { decode: 0 },
            WebSocket: { close: 0 }, MouseEvent: { initMouseEvent: 1 }, UIEvent: { initUIEvent: 1 }, KeyboardEvent: { initKeyboardEvent: 1 },
            TextEvent: { initTextEvent: 1 }, TimeEvent: { initTimeEvent: 1 },
            Selection: { collapse: 1, setPosition: 1, extend: 1, containsNode: 1 } };
Object.keys(OPS).forEach(function (k) {
    var d = Object.getOwnPropertyDescriptor(global, k);
    var P = d && typeof d.value === 'function' ? d.value.prototype : null;
    if (!P) return;
    Object.keys(OPS[k]).forEach(function (n) {
        var pd = Object.getOwnPropertyDescriptor(P, n);
        if (!pd || typeof pd.value !== 'function' || pd.value.length === OPS[k][n]) return;
        try { Object.defineProperty(pd.value, 'length', { value: OPS[k][n], configurable: true }); } catch (e) { }
    });
});
})();
/* (interface objects whose length the engine's constructor has otherwise: WebIDL 3.7.1) */
(function () {
var L = { Blob: 0, File: 2, FormData: 0, ProgressEvent: 1, PerformanceMark: 1, PerformanceObserverEntryList: 0, DOMException: 0, WebSocket: 1,
          CloseEvent: 1, SecurityPolicyViolationEvent: 1, PermissionStatus: 0, VideoFrame: 1, VideoColorSpace: 0, MediaMetadata: 0,
          PressureObserver: 1, Profiler: 1, ScrollTimeline: 0, TimeEvent: 0, TextEvent: 0, GamepadEvent: 1, DeviceOrientationEvent: 1, DeviceMotionEvent: 1 };
for (var k in L) {
    var d = Object.getOwnPropertyDescriptor(global, k);
    if (!d || typeof d.value !== 'function' || d.value.length === L[k]) continue;
    try { Object.defineProperty(d.value, 'length', { value: L[k], configurable: true }); } catch (e) { }
}
})();
})
