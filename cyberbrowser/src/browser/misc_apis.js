/*
 * misc_apis.js - small navigator interfaces: NetworkInformation (navigator.connection, Network Information API, with
 * saveData) and NavigatorUAData (navigator.userAgentData, User-Agent Client Hints), from the user agent string.
 * Windows and workers.  Installed by platform_api_install (fn(global, window)).
 */
(function (global, win) {
'use strict';
var Nav = win ? global.Navigator : global.WorkerNavigator;
if (!Nav || !Nav.prototype) return;
var P = Promise;
function TE(m) { return new TypeError(m); }
function iface(name, C, parent) {
    Object.defineProperty(C, 'name', { value: name, configurable: true });
    C.prototype = Object.create(parent ? parent.prototype : Object.prototype);
    if (parent) Object.setPrototypeOf(C, parent);
    Object.defineProperty(C.prototype, 'constructor', { value: C, writable: true, configurable: true });
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
    Object.defineProperty(C, 'prototype', { writable: false, enumerable: false, configurable: false });
    Object.defineProperty(global, name, { value: C, writable: true, configurable: true });
}
function getter(o, k, f) {
    var g = { [k]: function () { return f.call(this); } }[k];
    Object.defineProperty(g, 'name', { value: 'get ' + k });
    Object.defineProperty(o, k, { get: g, enumerable: true, configurable: true });
}
function method(o, k, len, f) {
    Object.defineProperty(f, 'name', { value: k });
    Object.defineProperty(f, 'length', { value: len });
    Object.defineProperty(o, k, { value: f, writable: true, enumerable: true, configurable: true });
}
var navGetter = function (k, f) {
    var g = { [k]: function () { if (!(this instanceof Nav)) throw TE('Illegal invocation'); return f(); } }[k];
    Object.defineProperty(g, 'name', { value: 'get ' + k });
    Object.defineProperty(Nav.prototype, k, { get: g, enumerable: true, configurable: true });
};

/* ---- NetworkInformation ---- */
if (typeof global.NetworkInformation !== 'function' && typeof global.EventTarget === 'function') {
    var NI = new WeakSet();
    var NetworkInformation = function () { throw TE("Failed to construct 'NetworkInformation': Illegal constructor"); };
    iface('NetworkInformation', NetworkInformation, global.EventTarget);
    var NP = NetworkInformation.prototype;
    var chk = function (o) { if (!NI.has(o)) throw TE('Illegal invocation'); };
    getter(NP, 'type', function () { chk(this); return 'unknown'; });
    getter(NP, 'effectiveType', function () { chk(this); return '4g'; });
    getter(NP, 'downlinkMax', function () { chk(this); return Infinity; });
    getter(NP, 'downlink', function () { chk(this); return 10; });
    getter(NP, 'rtt', function () { chk(this); return 50; });
    getter(NP, 'saveData', function () { chk(this); return false; });
    var hk = Symbol('onchange');
    var hg = function () { chk(this); return this[hk] || null; };
    var hs = function (f) {
        chk(this);
        var old = this[hk];
        if (old && old.__niL) this.removeEventListener('change', old.__niL);
        if (typeof f === 'function') { var self = this, l = function (e) { return f.call(self, e); }; try { Object.defineProperty(f, '__niL', { value: l, configurable: true }); } catch (e) { } this[hk] = f; this.addEventListener('change', l); }
        else this[hk] = null;
    };
    Object.defineProperty(hg, 'name', { value: 'get onchange' });
    Object.defineProperty(hs, 'name', { value: 'set onchange' });
    Object.defineProperty(NP, 'onchange', { get: hg, set: hs, enumerable: true, configurable: true });
    var conn = null;
    navGetter('connection', function () {
        if (!conn) { conn = new global.EventTarget(); Object.setPrototypeOf(conn, NP); NI.add(conn); }
        return conn;
    });
}

/* ---- IntersectionObserver's options and attributes (Intersection Observer 3.2): the native observer behind them ---- */
if (win && typeof global.IntersectionObserver === 'function' && !global.IntersectionObserver.__cyberIO) (function () {
    var NIO = global.IntersectionObserver, NP = NIO.prototype, D = new WeakMap();
    var SE = function (m) { return new global.DOMException(m, 'SyntaxError'); };
    var margin = function (v, what) {
        var str = String(v).trim();
        var parts = str ? str.split(/[ \t\n\f\r]+/) : ['0px'];
        if (parts.length > 4) throw SE("Failed to construct 'IntersectionObserver': " + what + " must be one to four lengths.");
        /* (absolute lengths in pixels, as computed values have them: 96px per inch) */
        var PX = { px: 1, cm: 96 / 2.54, mm: 96 / 25.4, q: 96 / 101.6, 'in': 96, pt: 96 / 72, pc: 16 };
        parts = parts.map(function (p) {
            var m = /^([+-]?(?:\d+(?:\.\d*)?|\.\d+)(?:e[+-]?\d+)?)(px|%|cm|mm|q|in|pt|pc)$/i.exec(p);
            if (!m) throw SE("Failed to construct 'IntersectionObserver': " + what + " must be specified in pixels or percent.");
            var u = m[2].toLowerCase(), v = Number(m[1]);
            if (u === '%' || u === 'px') return m[1] + u;
            return String(Math.trunc(v * PX[u])) + 'px';
        });
        var t = parts[0], r = parts[1] || t, b = parts[2] || t, l = parts[3] || r;
        return [t, r, b, l].join(' ');
    };
    /* (an entry: an IntersectionObserverEntry of its own, its attributes on the prototype for entries only; isVisible as
     * Intersection Observer 2 has it where the observer tracks visibility: no opacity, filter or transform on the way up) */
    var IOE = global.IntersectionObserverEntry, EP = IOE && IOE.prototype, ED = new WeakMap();
    var EK = ['time', 'rootBounds', 'boundingClientRect', 'intersectionRect', 'isIntersecting', 'isVisible', 'intersectionRatio', 'target'];
    var nget = {};
    if (EP) {
        EK.forEach(function (k) { var pd = Object.getOwnPropertyDescriptor(EP, k); nget[k] = pd && pd.get ? pd.get : null; });
        EK.forEach(function (k) { getter(EP, k, function () { var d = ED.get(this); if (!d) throw TE('Illegal invocation'); return d[k]; }); });
        if (!Object.prototype.hasOwnProperty.call(EP, Symbol.toStringTag)) Object.defineProperty(EP, Symbol.toStringTag, { value: 'IntersectionObserverEntry', configurable: true });
    }
    var visibleOf = function (t) {
        for (var e = t; e && e.nodeType === 1; e = e.parentElement || (e.getRootNode && e.getRootNode().host) || null) {
            var cs;
            try { cs = global.getComputedStyle(e); } catch (x) { return false; }
            if (cs.visibility === 'hidden' || cs.visibility === 'collapse') return false;
            if (parseFloat(cs.opacity) < 1) return false;
            if (cs.filter && cs.filter !== 'none') return false;
            if (cs.transform && cs.transform !== 'none' && !/^matrix\(1, 0, 0, 1, /.test(cs.transform)) return false;
        }
        return true;
    };
    var wrapEntry = function (e, tv) {
        if (!EP || !e || typeof e !== 'object' || ED.has(e)) return e;
        var d = {};
        EK.forEach(function (k) { if (k === 'isVisible') return; d[k] = Object.prototype.hasOwnProperty.call(e, k) ? e[k] : nget[k] ? nget[k].call(e) : undefined; });
        d.isVisible = tv ? !!d.isIntersecting && visibleOf(d.target) : false;
        var o = Object.create(EP);
        ED.set(o, d);
        return o;
    };
    var IO = function IntersectionObserver(callback, options) {
        if (!new.target) throw TE("Failed to construct 'IntersectionObserver': Please use the 'new' operator");
        if (typeof callback !== 'function') throw TE("Failed to construct 'IntersectionObserver': The callback provided as parameter 1 is not a function.");
        var o = options === undefined || options === null ? {} : options;
        if (typeof o !== 'object' && typeof o !== 'function') throw TE("Failed to construct 'IntersectionObserver': The provided value is not of type 'IntersectionObserverInit'.");
        var root = o.root === undefined ? null : o.root;
        if (root !== null && !(typeof root === 'object' && (root.nodeType === 1 || root.nodeType === 9))) throw TE("Failed to construct 'IntersectionObserver': Failed to read the 'root' property: The provided value is not of type '(Document or Element)'.");
        var rm = margin(o.rootMargin === undefined ? '0px' : o.rootMargin, 'rootMargin');
        var sm = margin(o.scrollMargin === undefined ? '0px' : o.scrollMargin, 'scrollMargin');
        var th = o.threshold === undefined ? [0] : (o.threshold !== null && typeof o.threshold === 'object' && typeof o.threshold[Symbol.iterator] === 'function' ? Array.from(o.threshold) : [o.threshold]);
        th = th.map(function (x) {
            var n = Number(x);
            if (!isFinite(n)) throw TE("Failed to construct 'IntersectionObserver': The provided double value is non-finite.");
            if (n < 0 || n > 1) throw new RangeError("Failed to construct 'IntersectionObserver': Threshold values must be numbers between 0 and 1.");
            return n;
        }).sort(function (x, y) { return x - y; });
        if (!th.length) th = [0];
        var delay = o.delay === undefined ? 0 : Number(o.delay) || 0, tv = !!o.trackVisibility;
        if (tv && delay < 100) delay = 100;
        var cb = function (entries, obs) {
            var list = Array.prototype.map.call(entries || [], function (x) { return wrapEntry(x, tv); });
            return callback.call(this, list, obs);
        };
        var n = Reflect.construct(NIO, [cb, { root: root, rootMargin: rm, threshold: th }], new.target);
        ['root', 'rootMargin', 'thresholds'].forEach(function (k) { try { delete n[k]; } catch (e) { } });
        D.set(n, { root: root, rootMargin: rm, scrollMargin: sm, thresholds: Object.freeze(th.slice()), delay: delay, trackVisibility: tv });
        return n;
    };
    IO.prototype = NP;
    Object.defineProperty(NP, 'constructor', { value: IO, writable: true, configurable: true });
    Object.defineProperty(IO, 'length', { value: 1 });
    Object.defineProperty(IO, '__cyberIO', { value: true });
    if (!Object.prototype.hasOwnProperty.call(NP, Symbol.toStringTag)) Object.defineProperty(NP, Symbol.toStringTag, { value: 'IntersectionObserver', configurable: true });
    ['root', 'rootMargin', 'scrollMargin', 'thresholds', 'delay', 'trackVisibility'].forEach(function (k) {
        getter(NP, k, function () { var d = D.get(this); if (!d) throw TE('Illegal invocation'); return d[k]; });
    });
    /* (disconnect, takeRecords: on an observer only) */
    ['disconnect', 'takeRecords'].forEach(function (k) {
        var f = NP[k];
        if (typeof f !== 'function') return;
        method(NP, k, 0, { [k]: function () {
            var d_ = D.get(this);
            if (!d_) throw TE("Failed to execute '" + k + "' on 'IntersectionObserver': Illegal invocation");
            var r_ = f.apply(this, arguments);
            return k === 'takeRecords' && r_ ? Array.prototype.map.call(r_, function (x) { return wrapEntry(x, d_.trackVisibility); }) : r_;
        } }[k]);
    });
    ['observe', 'unobserve'].forEach(function (k) {
        var f = NP[k];
        if (typeof f !== 'function') return;
        method(NP, k, 1, { [k]: function (target) {
            if (!(target !== null && typeof target === 'object' && target.nodeType === 1 && typeof target.getBoundingClientRect === 'function')) throw TE("Failed to execute '" + k + "' on 'IntersectionObserver': parameter 1 is not of type 'Element'.");
            return f.call(this, target);
        } }[k]);
    });
    Object.defineProperty(global, 'IntersectionObserver', { value: IO, writable: true, configurable: true });
})();

/* ---- Permissions (W3C Permissions): navigator.permissions.query, PermissionStatus with change events; the states per
 * origin and name in __cyberShared, so a testdriver set_permission in the window reaches its workers' statuses ---- */
if (typeof global.EventTarget === 'function' && !(global.Permissions && global.Permissions.__cyberPerms)) (function () {
    var SH = global.__cyberShared && typeof global.__cyberShared === 'object' ? global.__cyberShared : {};
    var PS = SH.perms || (SH.perms = { states: {}, statuses: [] });
    var NAMES = ['accelerometer', 'ambient-light-sensor', 'background-fetch', 'background-sync', 'bluetooth', 'camera', 'captured-surface-control',
                 'clipboard-read', 'clipboard-write', 'display-capture', 'fullscreen', 'geolocation', 'gyroscope', 'idle-detection', 'keyboard-lock',
                 'local-fonts', 'magnetometer', 'microphone', 'midi', 'nfc', 'notifications', 'payment-handler', 'periodic-background-sync',
                 'persistent-storage', 'pointer-lock', 'push', 'screen-wake-lock', 'speaker-selection', 'storage-access', 'system-wake-lock',
                 'top-level-storage-access', 'window-management', 'xr-spatial-tracking', 'web-app-installation', 'local-network-access'];
    var origin = function () { try { return String(global.location.origin); } catch (e) { return 'null'; } };
    var keyOf = function (name) { return origin() + ' ' + name; };
    var stateOf = function (name) { var v = PS.states[keyOf(name)]; return v === 'granted' || v === 'denied' ? v : 'prompt'; };
    var Permissions = function () { throw TE("Failed to construct 'Permissions': Illegal constructor"); };
    iface('Permissions', Permissions, null);
    Object.defineProperty(Permissions, '__cyberPerms', { value: true });
    var PermissionStatus = function () { throw TE("Failed to construct 'PermissionStatus': Illegal constructor"); };
    iface('PermissionStatus', PermissionStatus, global.EventTarget);
    var ST = new WeakMap();
    var chk = function (o) { var d = ST.get(o); if (!d) throw TE('Illegal invocation'); return d; };
    getter(PermissionStatus.prototype, 'state', function () { return chk(this).state; });
    getter(PermissionStatus.prototype, 'name', function () { return chk(this).name; });
    var hk = Symbol('onchange');
    var hg = function () { chk(this); return this[hk] || null; };
    var hs = function (f) {
        chk(this);
        var old = this[hk];
        if (old && old.__psL) this.removeEventListener('change', old.__psL);
        if (typeof f === 'function') { var self = this, l = function (e) { return f.call(self, e); }; try { Object.defineProperty(f, '__psL', { value: l, configurable: true }); } catch (e) { } this[hk] = f; this.addEventListener('change', l); }
        else this[hk] = null;
    };
    Object.defineProperty(hg, 'name', { value: 'get onchange' });
    Object.defineProperty(hs, 'name', { value: 'set onchange' });
    Object.defineProperty(PermissionStatus.prototype, 'onchange', { get: hg, set: hs, enumerable: true, configurable: true });
    var makeStatus = function (name) {
        var o = new global.EventTarget();
        Object.setPrototypeOf(o, PermissionStatus.prototype);
        ST.set(o, { name: name, state: stateOf(name), key: keyOf(name), Ev: global.Event, later: global.setTimeout.bind(global) });
        PS.statuses.push({ status: o, data: ST.get(o) });
        if (PS.statuses.length > 500) PS.statuses.shift();
        return o;
    };
    method(Permissions.prototype, 'query', 1, function query(descriptor) {
        try {
            if (!(this instanceof Permissions)) throw TE('Illegal invocation');
            if (arguments.length < 1) throw TE("Failed to execute 'query' on 'Permissions': 1 argument required, but only 0 present.");
            if (descriptor === null || (typeof descriptor !== 'object' && typeof descriptor !== 'function'))
                throw TE("Failed to execute 'query' on 'Permissions': The provided value is not of type 'PermissionDescriptor'.");
            var name = descriptor.name;
            if (name === undefined) throw TE("Failed to execute 'query' on 'Permissions': Failed to read the 'name' property from 'PermissionDescriptor': Required member is undefined.");
            name = String(name);
            if (NAMES.indexOf(name) < 0) throw TE("Failed to execute 'query' on 'Permissions': Failed to read the 'name' property from 'PermissionDescriptor': The provided value '" + name + "' is not a valid enum value of type PermissionName.");
            /* (the descriptor's other members, read as their dictionaries would be: midi's sysex, push's userVisibleOnly) */
            if (name === 'midi') void !!descriptor.sysex;
            if (name === 'push') void !!descriptor.userVisibleOnly;
            /* (a document that is not fully active: InvalidStateError) */
            if (win && global.document && global.document.defaultView !== global && global.document.defaultView !== null) { }
            if (win && global.document && !global.document.defaultView) throw new global.DOMException('The document is not fully active.', 'InvalidStateError');
            return P.resolve(makeStatus(name));
        } catch (e) { return P.reject(e); }
    });
    var perms = null;
    navGetter('permissions', function () { if (!perms) perms = Object.create(Permissions.prototype); return perms; });
    try { if (global.navigator && Object.prototype.hasOwnProperty.call(global.navigator, 'permissions')) delete global.navigator.permissions; } catch (e) { }
    Object.defineProperty(global, '__cyberPermissionGet', { configurable: true, value: function (name) { return stateOf(String(name)); } });
    /* (testdriver set_permission: the state for this origin, and a change event at every status of it whose state changes) */
    Object.defineProperty(global, '__cyberPermissionSet', { configurable: true, value: function (name, state) {
        name = String(name);
        state = String(state);
        if (state !== 'granted' && state !== 'denied' && state !== 'prompt') return;
        var key = keyOf(name);
        PS.states[key] = state;
        PS.statuses.forEach(function (e) {
            if (e.data.key !== key || e.data.state === state) return;
            e.data.state = state;
            var st = e.status, d = e.data;
            /* (in a task of the realm it was made in, an event of that realm's) */
            d.later(function () { try { st.dispatchEvent(new d.Ev('change')); } catch (x) { } }, 0);
        });
    } });
})();

/* ---- the Badging API: navigator.setAppBadge and clearAppBadge (no badge to show here: their checks only) ---- */
(function () {
    var NavC = win ? global.Navigator : global.WorkerNavigator || global.Navigator;
    var NP = NavC && NavC.prototype;
    if (!NP || typeof NP.setAppBadge === 'function') return;
    var check = function (what) {
        if (typeof global.WorkerGlobalScope === 'function' && global instanceof global.WorkerGlobalScope) return;
        if (win) {
            var d = global.document;
            if (!d || !d.defaultView) throw new global.DOMException("Failed to execute '" + what + "' on 'Navigator': The document is not fully active.", 'InvalidStateError');
            /* (a frame of another origin than its top-level's: SecurityError) */
            var top = null;
            try { top = global.top; void top.location.href; } catch (e) { throw new global.DOMException("Failed to execute '" + what + "' on 'Navigator': The badge may only be set by a top-level or same-origin frame.", 'SecurityError'); }
        }
    };
    var m = function (name, len, f) {
        var w = { [name]: function () {
            try {
                if (!(this instanceof NavC)) throw TE('Illegal invocation');
                check(name);
                return f.apply(this, arguments);
            } catch (e) { return P.reject(e); }
        } }[name];
        Object.defineProperty(w, 'length', { value: len });
        Object.defineProperty(NP, name, { value: w, writable: true, enumerable: true, configurable: true });
    };
    m('setAppBadge', 0, function (contents) {
        if (contents !== undefined) {
            /* ([EnforceRange] unsigned long long) */
            if (contents !== null && typeof contents === 'object') throw TE("Failed to execute 'setAppBadge' on 'Navigator': Value is not of type 'unsigned long long'.");
            var n = Number(contents);
            if (!isFinite(n)) throw TE("Failed to execute 'setAppBadge' on 'Navigator': Value is not a finite number.");
            n = Math.trunc(n);
            if (n < 0 || n > Number.MAX_SAFE_INTEGER) throw TE("Failed to execute 'setAppBadge' on 'Navigator': Value is outside the 'unsigned long long' value range.");
        }
        return P.resolve(undefined);
    });
    m('clearAppBadge', 0, function () { return P.resolve(undefined); });
    if (win && global.__cyberSecureOnly) { global.__cyberSecureOnly.push([NP, 'setAppBadge']); global.__cyberSecureOnly.push([NP, 'clearAppBadge']); }
})();

/* ---- Picture-in-Picture: a video's requestPictureInPicture, the document's pictureInPictureElement and
 * exitPictureInPicture; the window a PictureInPictureWindow of the IDL bundle's (idl_apis3_impl.js __cyberPiPWindow);
 * no window is shown here ---- */
if (win && global.HTMLVideoElement && global.document && !Object.getOwnPropertyDescriptor(global.HTMLVideoElement.prototype, 'requestPictureInPicture')) (function () {
    var VP = global.HTMLVideoElement.prototype, DP = global.Document.prototype;
    var cur = null, curWin = null;
    var DE = function (n, m) { return new global.DOMException(m, n); };
    var enabled = function (doc) {
        if (!doc || !doc.defaultView) return false;
        if (typeof global.__cyberPermissionsPolicyAllows === 'function' && !global.__cyberPermissionsPolicyAllows('picture-in-picture')) return false;
        return true;
    };
    var makeWin = function (v) {
        void global.PictureInPictureWindow;
        var w = typeof global.__cyberPiPWindow === 'function' ? global.__cyberPiPWindow(v.videoWidth || 300, v.videoHeight || 150) : null;
        return w;
    };
    var fire = function (v, type, w) {
        var C = global.PictureInPictureEvent, ev;
        try { ev = typeof C === 'function' && w ? new C(type, { bubbles: true, pictureInPictureWindow: w }) : new global.Event(type, { bubbles: true }); }
        catch (e) { ev = new global.Event(type, { bubbles: true }); }
        if (typeof global.__cyberDispatchTrusted === 'function') global.__cyberDispatchTrusted(v, ev); else v.dispatchEvent(ev);
    };
    var leave = function () {
        if (!cur) return;
        var v = cur, w = curWin;
        cur = null;
        curWin = null;
        if (w && typeof global.__cyberPiPClose === 'function') global.__cyberPiPClose(w);
        global.setTimeout(function () { fire(v, 'leavepictureinpicture', w); }, 0);
    };
    /* (the engine's stub on the document: this one's instead) */
    try { if (Object.prototype.hasOwnProperty.call(global.document, 'exitPictureInPicture')) delete global.document.exitPictureInPicture; } catch (e) { }
    var def = function (o, n, f, len) {
        var g = f;
        Object.defineProperty(g, 'name', { value: n });
        Object.defineProperty(g, 'length', { value: len });
        Object.defineProperty(o, n, { value: g, writable: true, enumerable: true, configurable: true });
    };
    def(VP, 'requestPictureInPicture', function () {
        var v = this;
        try {
            if (!(v instanceof global.HTMLVideoElement)) throw new TypeError('Illegal invocation');
            var doc = v.ownerDocument;
            if (!enabled(doc)) throw DE('NotSupportedError', 'Picture-in-Picture is disabled.');
            if (v.hasAttribute('disablepictureinpicture')) throw DE('InvalidStateError', 'disablePictureInPicture attribute is present.');
            if (v.readyState === 0) throw DE('InvalidStateError', 'Metadata for the video element are not loaded yet.');
            if (v.videoWidth === 0 && v.videoHeight === 0 && v.readyState > 0) throw DE('InvalidStateError', 'The video element has no video track.');
            if (cur === v) return Promise.resolve(curWin);
            var act = typeof global.__cyberTransientActivation === 'function' && global.__cyberTransientActivation();
            if (!act && !cur) throw DE('NotAllowedError', 'Must be handling a user gesture if there isn\'t already an element in Picture-in-Picture.');
            if (act && !cur && typeof global.__cyberConsumeActivation === 'function') global.__cyberConsumeActivation();
            if (cur) leave();
            var w = makeWin(v);
            cur = v;
            curWin = w;
            return new Promise(function (res, rej) {
                global.setTimeout(function () {
                    /* (disablePictureInPicture set meanwhile: not entered) */
                    if (v.hasAttribute('disablepictureinpicture')) { if (cur === v) { cur = null; curWin = null; } rej(DE('InvalidStateError', 'disablePictureInPicture attribute is present.')); return; }
                    fire(v, 'enterpictureinpicture', w);
                    res(w);
                }, 0);
            });
        } catch (e) { return Promise.reject(e); }
    }, 0);
    def(DP, 'exitPictureInPicture', function () {
        if (!(this instanceof global.Document)) return Promise.reject(new TypeError('Illegal invocation'));
        if (!cur || cur.ownerDocument !== this) return Promise.reject(DE('InvalidStateError', 'There is no Picture-in-Picture element in this document.'));
        leave();
        return new Promise(function (res) { global.setTimeout(function () { res(undefined); }, 0); });
    }, 0);
    var getter = function (o, n, f) {
        var g = { [n]: f }[n];
        Object.defineProperty(g, 'name', { value: 'get ' + n });
        Object.defineProperty(o, n, { get: g, enumerable: true, configurable: true });
    };
    getter(DP, 'pictureInPictureEnabled', function () {
        if (!(this instanceof global.Document)) throw new TypeError('Illegal invocation');
        return enabled(this);
    });
    /* (the element, retargeted against the document or shadow root asked) */
    var pipEl = function (root) {
        if (!cur || !cur.isConnected) return null;
        var n = cur;
        while (n) {
            var r = n.getRootNode();
            if (r === root) return n;
            if (!r || !r.host) return null;
            n = r.host;
        }
        return null;
    };
    getter(DP, 'pictureInPictureElement', function () {
        if (!(this instanceof global.Document)) throw new TypeError('Illegal invocation');
        if (!cur || cur.ownerDocument !== this) return null;
        return cur.isConnected ? pipEl(this) : cur;
    });
    if (global.ShadowRoot) getter(global.ShadowRoot.prototype, 'pictureInPictureElement', function () {
        if (!(this instanceof global.ShadowRoot)) throw new TypeError('Illegal invocation');
        return pipEl(this);
    });
    getter(VP, 'disablePictureInPicture', function () {
        if (!(this instanceof global.HTMLVideoElement)) throw new TypeError('Illegal invocation');
        return this.hasAttribute('disablepictureinpicture');
    });
    (function () {
        var d = Object.getOwnPropertyDescriptor(VP, 'disablePictureInPicture');
        var s = { disablePictureInPicture: function (v) {
            if (!(this instanceof global.HTMLVideoElement)) throw new TypeError('Illegal invocation');
            if (v) { this.setAttribute('disablepictureinpicture', ''); if (cur === this) leave(); }
            else this.removeAttribute('disablepictureinpicture');
        } }.disablePictureInPicture;
        Object.defineProperty(s, 'name', { value: 'set disablePictureInPicture' });
        Object.defineProperty(VP, 'disablePictureInPicture', { get: d.get, set: s, enumerable: true, configurable: true });
    })();
    ['onenterpictureinpicture', 'onleavepictureinpicture'].forEach(function (n) {
        if (Object.getOwnPropertyDescriptor(VP, n)) return;
        var type = n.slice(2), key = Symbol(n);
        var g = { [n]: function () { if (!(this instanceof global.HTMLVideoElement)) throw new TypeError('Illegal invocation'); return this[key] || null; } }[n], s = { [n]: function (f) {
            if (!(this instanceof global.HTMLVideoElement)) throw new TypeError('Illegal invocation');
            if (this[key]) this.removeEventListener(type, this[key].w);
            var fn = typeof f === 'function' ? f : null;
            this[key] = fn;
            if (fn) { var self = this; fn.w = function (e) { return self[key] && self[key].call(self, e); }; this.addEventListener(type, fn.w); }
        } }[n];
        Object.defineProperty(g, 'name', { value: 'get ' + n });
        Object.defineProperty(s, 'name', { value: 'set ' + n });
        Object.defineProperty(VP, n, { get: g, set: s, enumerable: true, configurable: true });
    });
})();

/* ---- Media Source Extensions' interfaces (media_source_api.c): their WebIDL shape; event handler attributes, class
 * strings, canConstructInDedicatedWorker (false: no MSE in workers here), the live seekable range ---- */
if (win && typeof global.MediaSource === 'function' && !Object.getOwnPropertyDescriptor(global.MediaSource, 'canConstructInDedicatedWorker')) (function () {
    var handlers = function (C, names) {
        if (typeof C !== 'function' || !C.prototype) return;
        var P_ = C.prototype;
        names.forEach(function (n) {
            if (Object.getOwnPropertyDescriptor(P_, n)) return;
            var type = n.slice(2), key = Symbol(n);
            var g = { [n]: function () { if (!(this instanceof C)) throw new TypeError('Illegal invocation'); return this[key] || null; } }[n];
            var s = { [n]: function (v) {
                if (!(this instanceof C)) throw new TypeError('Illegal invocation');
                var f = typeof v === 'function' || (v !== null && typeof v === 'object') ? v : null;
                this[key] = f;
                if (typeof global.__cyberHandlerSeq === 'function') global.__cyberHandlerSeq(this, type, f);
            } }[n];
            Object.defineProperty(g, 'name', { value: 'get ' + n });
            Object.defineProperty(s, 'name', { value: 'set ' + n });
            Object.defineProperty(P_, n, { get: g, set: s, enumerable: true, configurable: true });
        });
    };
    var tag = function (C, name) {
        if (typeof C === 'function' && C.prototype && !Object.prototype.hasOwnProperty.call(C.prototype, Symbol.toStringTag))
            Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
    };
    var hide = function (name) {
        var d = Object.getOwnPropertyDescriptor(global, name);
        if (d && d.enumerable && 'value' in d) Object.defineProperty(global, name, { value: d.value, writable: true, enumerable: false, configurable: true });
    };
    var MS = global.MediaSource;
    handlers(MS, ['onsourceopen', 'onsourceended', 'onsourceclose']);
    handlers(global.SourceBuffer, ['onupdatestart', 'onupdate', 'onupdateend', 'onerror', 'onabort']);
    handlers(global.SourceBufferList, ['onaddsourcebuffer', 'onremovesourcebuffer']);
    handlers(global.ManagedMediaSource, ['onstartstreaming', 'onendstreaming']);
    tag(MS, 'MediaSource');
    tag(global.SourceBuffer, 'SourceBuffer');
    tag(global.SourceBufferList, 'SourceBufferList');
    tag(global.ManagedMediaSource, 'ManagedMediaSource');
    ['MediaSource', 'SourceBuffer', 'SourceBufferList', 'ManagedMediaSource', 'ManagedSourceBuffer'].forEach(hide);
    var cw = function () { return false; };
    Object.defineProperty(cw, 'name', { value: 'get canConstructInDedicatedWorker' });
    Object.defineProperty(MS, 'canConstructInDedicatedWorker', { get: cw, enumerable: true, configurable: true });
    var MP = MS.prototype;
    var op = function (n, len, f) {
        if (Object.getOwnPropertyDescriptor(MP, n)) return;
        Object.defineProperty(f, 'name', { value: n });
        Object.defineProperty(f, 'length', { value: len });
        Object.defineProperty(MP, n, { value: f, writable: true, enumerable: true, configurable: true });
    };
    var LIVE = Symbol('liveSeekable');
    op('setLiveSeekableRange', 2, function (start, end) {
        if (!(this instanceof MS)) throw new TypeError('Illegal invocation');
        if (arguments.length < 2) throw new TypeError("Failed to execute 'setLiveSeekableRange' on 'MediaSource': 2 arguments required, but only " + arguments.length + ' present.');
        if (this.readyState !== 'open') throw new global.DOMException("Failed to execute 'setLiveSeekableRange' on 'MediaSource': The MediaSource's readyState is not 'open'.", 'InvalidStateError');
        var a = Number(start), b = Number(end);
        if (!isFinite(a) || !isFinite(b)) throw new TypeError("Failed to execute 'setLiveSeekableRange' on 'MediaSource': The provided double value is non-finite.");
        if (a < 0 || a > b) throw new TypeError("Failed to execute 'setLiveSeekableRange' on 'MediaSource': The start provided is outside the range.");
        this[LIVE] = [a, b];
    });
    op('clearLiveSeekableRange', 0, function () {
        if (!(this instanceof MS)) throw new TypeError('Illegal invocation');
        if (this.readyState !== 'open') throw new global.DOMException("Failed to execute 'clearLiveSeekableRange' on 'MediaSource': The MediaSource's readyState is not 'open'.", 'InvalidStateError');
        this[LIVE] = null;
    });
})();

/* ---- HTMLIFrameElement.csp (CSP Embedded Enforcement): its csp attribute, reflected ---- */
if (win && global.HTMLIFrameElement && global.HTMLIFrameElement.prototype && !Object.getOwnPropertyDescriptor(global.HTMLIFrameElement.prototype, 'csp')) (function () {
    var IF = global.HTMLIFrameElement;
    var g = function () { if (!(this instanceof IF)) throw TE('Illegal invocation'); var v = this.getAttribute('csp'); return v === null ? '' : v; };
    var st = function (v) { if (!(this instanceof IF)) throw TE('Illegal invocation'); this.setAttribute('csp', String(v)); };
    Object.defineProperty(g, 'name', { value: 'get csp' });
    Object.defineProperty(st, 'name', { value: 'set csp' });
    Object.defineProperty(IF.prototype, 'csp', { get: g, set: st, enumerable: true, configurable: true });
    /* (connectionAllowlist, Connection Allowlists' embedded enforcement: its connectionallowlist attribute, reflected) */
    if (!Object.getOwnPropertyDescriptor(IF.prototype, 'connectionAllowlist')) {
        var cg = function () { if (!(this instanceof IF)) throw TE('Illegal invocation'); var v = this.getAttribute('connectionallowlist'); return v === null ? '' : v; };
        var cs = function (v) { if (!(this instanceof IF)) throw TE('Illegal invocation'); this.setAttribute('connectionallowlist', String(v)); };
        Object.defineProperty(cg, 'name', { value: 'get connectionAllowlist' });
        Object.defineProperty(cs, 'name', { value: 'set connectionAllowlist' });
        Object.defineProperty(IF.prototype, 'connectionAllowlist', { get: cg, set: cs, enumerable: true, configurable: true });
    }
})();

/* ---- SVGAElement.referrerPolicy: its referrerpolicy attribute, an enumerated one ---- */
if (win && global.SVGAElement && global.SVGAElement.prototype && !Object.getOwnPropertyDescriptor(global.SVGAElement.prototype, 'referrerPolicy')) (function () {
    var C = global.SVGAElement, POL = ['no-referrer', 'no-referrer-when-downgrade', 'same-origin', 'origin', 'strict-origin', 'origin-when-cross-origin',
                                       'strict-origin-when-cross-origin', 'unsafe-url'];
    var g = function () { if (!(this instanceof C)) throw TE('Illegal invocation'); var v = this.getAttribute('referrerpolicy'); v = v === null ? '' : v.toLowerCase(); return POL.indexOf(v) >= 0 ? v : ''; };
    var st = function (v) { if (!(this instanceof C)) throw TE('Illegal invocation'); this.setAttribute('referrerpolicy', String(v)); };
    Object.defineProperty(g, 'name', { value: 'get referrerPolicy' });
    Object.defineProperty(st, 'name', { value: 'set referrerPolicy' });
    Object.defineProperty(C.prototype, 'referrerPolicy', { get: g, set: st, enumerable: true, configurable: true });
})();

/* ---- slots (DOM 4.2.2.x): find a slot, find (flattened) slottables, manual assignment (HTMLSlotElement.assign) ---- */
if (win && global.HTMLSlotElement && global.HTMLSlotElement.prototype && global.ShadowRoot && !global.HTMLSlotElement.__cyberSlots) (function () {
    var SP = global.HTMLSlotElement.prototype, SR = global.ShadowRoot;
    Object.defineProperty(global.HTMLSlotElement, '__cyberSlots', { value: true });
    var manual = new WeakMap();   /* (slot -> its manually assigned nodes) */
    var isSlottable = function (n) { return n && (n.nodeType === 1 || n.nodeType === 3); };
    var isSlot = function (n) { return n && n.nodeType === 1 && n.localName === 'slot' && n.namespaceURI === 'http://www.w3.org/1999/xhtml'; };
    var shadowOf = function (n) { var r = n && n.getRootNode && n.getRootNode(); return r instanceof SR ? r : null; };
    var slotsIn = function (root) { return Array.prototype.filter.call(root.querySelectorAll('slot'), isSlot); };
    var nameOf = function (n) { if (n.nodeType !== 1) return ''; var v = n.getAttribute('slot'); return v === null ? '' : v; };
    var slotNameOf = function (sl) { var v = sl.getAttribute('name'); return v === null ? '' : v; };
    function findSlot(node, open) {
        var parent = node.parentNode;
        if (!parent || parent.nodeType !== 1) return null;
        var sh = parent.shadowRoot || parent.__shadowRoot || null;
        if (!sh) return null;
        if (open && sh.mode !== 'open') return null;
        var all = slotsIn(sh);
        if (sh.slotAssignment === 'manual') {
            for (var i = 0; i < all.length; i++) { var m = manual.get(all[i]); if (m && m.indexOf(node) >= 0) return all[i]; }
            return null;
        }
        var want = node.nodeType === 1 ? nameOf(node) : '';
        for (var j = 0; j < all.length; j++) if (slotNameOf(all[j]) === want) return all[j];
        return null;
    }
    function findSlottables(slot) {
        var root = shadowOf(slot);
        if (!root) return [];
        var host = root.host, out = [];
        if (root.slotAssignment === 'manual') {
            (manual.get(slot) || []).forEach(function (n) { if (n.parentNode === host && out.indexOf(n) < 0) out.push(n); });
            return out;
        }
        for (var c = host.firstChild; c; c = c.nextSibling) if (isSlottable(c) && findSlot(c, false) === slot) out.push(c);
        return out;
    }
    function flattened(slot) {
        if (!shadowOf(slot)) return [];
        var list = findSlottables(slot), out = [];
        if (!list.length) for (var c = slot.firstChild; c; c = c.nextSibling) if (isSlottable(c)) list.push(c);
        list.forEach(function (n) { if (isSlot(n) && shadowOf(n)) out.push.apply(out, flattened(n)); else out.push(n); });
        return out;
    }
    var chk = function (o) { if (!(o instanceof global.HTMLSlotElement)) throw TE('Illegal invocation'); };
    /* (the engine's own answers where no slot is assigned by hand: what pages that render by them have seen) */
    var origAN = SP.assignedNodes, origAE = SP.assignedElements, ELPd = global.Element && Object.getOwnPropertyDescriptor(global.Element.prototype, 'assignedSlot');
    var TXPd = global.Text && Object.getOwnPropertyDescriptor(global.Text.prototype, 'assignedSlot');
    var manualRoot = function (n) { var r = shadowOf(n); return !!(r && r.slotAssignment === 'manual'); };
    var hostManual = function (n) { var p = n && n.parentNode, sh = p && p.nodeType === 1 ? (p.shadowRoot || p.__shadowRoot) : null; return !!(sh && sh.slotAssignment === 'manual'); };
    var SLOT_MODE = 'nodes';
    method(SP, 'assignedNodes', 0, function assignedNodes(options) {
        chk(this);
        if (SLOT_MODE === 'manual' && !manualRoot(this) && typeof origAN === 'function') return origAN.call(this, options);
        return options && options.flatten ? flattened(this) : findSlottables(this);
    });
    method(SP, 'assignedElements', 0, function assignedElements(options) {
        chk(this);
        if (SLOT_MODE === 'manual' && !manualRoot(this) && typeof origAE === 'function') return origAE.call(this, options);
        return (options && options.flatten ? flattened(this) : findSlottables(this)).filter(function (n) { return n.nodeType === 1; });
    });
    /* (signal a slot change: once a mutation may have changed the assigned nodes of a shadow tree's slots, in a
     * microtask each slot whose nodes are now others gets slotchange, DOM 4.2.2.5) */
    var slotSeen = new WeakMap(), rootSlots = new WeakMap(), dirtyRoots = [], slotTask = false;
    var sameList = function (a, b) { if (a.length !== b.length) return false; for (var i = 0; i < a.length; i++) if (a[i] !== b[i]) return false; return true; };
    var slotFlush = function () {
        slotTask = false;
        var roots = dirtyRoots;
        dirtyRoots = [];
        var fire = [];
        roots.forEach(function (root) {
            var now = Array.prototype.slice.call(root.querySelectorAll('slot'));
            var before = rootSlots.get(root) || [];
            before.forEach(function (s) { if (now.indexOf(s) < 0) { var p = slotSeen.get(s) || []; slotSeen.set(s, []); if (p.length) fire.push(s); } });
            now.forEach(function (s) {
                var cur = findSlottables(s), p = slotSeen.get(s) || [];
                slotSeen.set(s, cur);
                if (!sameList(cur, p)) fire.push(s);
            });
            rootSlots.set(root, now);
        });
        fire.forEach(function (s) { try { s.dispatchEvent(new global.Event('slotchange', { bubbles: true })); } catch (e) { } });
    };
    var slotSignal = function (n) {
        var root = null;
        try {
            if (n && n.nodeType === 1 && (n.__shadowRoot || n.shadowRoot)) root = n.__shadowRoot || n.shadowRoot;
            else if (n && n.getRootNode) { var r = n.getRootNode(); if (global.ShadowRoot && r instanceof global.ShadowRoot) root = r; }
        } catch (e) { root = null; }
        if (!root) return;
        if (dirtyRoots.indexOf(root) < 0) dirtyRoots.push(root);
        if (!slotTask) { slotTask = true; global.queueMicrotask(slotFlush); }
    };
    Object.defineProperty(global, '__cyberSlotSignal', { value: slotSignal, configurable: true });
    method(SP, 'assign', 0, function assign() {
        chk(this);
        slotSignal(this);
        var nodes = [];
        for (var i = 0; i < arguments.length; i++) {
            var n = arguments[i];
            if (!(n && (n.nodeType === 1 || n.nodeType === 3))) throw TE("Failed to execute 'assign' on 'HTMLSlotElement': parameter " + (i + 1) + " is not of type '(Element or Text)'.");
            if (nodes.indexOf(n) < 0) nodes.push(n);
        }
        /* (a node assigned here leaves the slot it was assigned to) */
        var self = this;
        nodes.forEach(function (n) {
            var prev = n.__cyberManualSlot;
            if (prev && prev !== self) { var m = manual.get(prev); if (m) manual.set(prev, m.filter(function (x) { return x !== n; })); }
            try { Object.defineProperty(n, '__cyberManualSlot', { value: self, configurable: true, writable: true }); } catch (e) { }
        });
        (manual.get(this) || []).forEach(function (n) { if (nodes.indexOf(n) < 0 && n.__cyberManualSlot === self) { try { delete n.__cyberManualSlot; } catch (e) { } } });
        manual.set(this, nodes);
    });
    var as = function () {
        if (!(this && (this.nodeType === 1 || this.nodeType === 3))) throw TE('Illegal invocation');
        if (SLOT_MODE !== 'all' && !hostManual(this)) { var d0 = this.nodeType === 1 ? ELPd : TXPd; if (d0 && d0.get) return d0.get.call(this); }
        return findSlot(this, true);
    };
    Object.defineProperty(as, 'name', { value: 'get assignedSlot' });
    /* (the slot a node is assigned to, closed shadow trees too: the event path's, event_path.c) */
    Object.defineProperty(global, '__cyberSlotFor', { configurable: true, value: function (n) { try { return findSlot(n, false); } catch (e) { return null; } } });
    [global.Element && global.Element.prototype, global.Text && global.Text.prototype].forEach(function (P) {
        if (P) Object.defineProperty(P, 'assignedSlot', { get: as, enumerable: true, configurable: true });
    });
})();

/* ---- NavigatorUAData (secure contexts) ---- */
if (typeof global.NavigatorUAData !== 'function') {
    var UA = new WeakSet();
    var NavigatorUAData = function () { throw TE("Failed to construct 'NavigatorUAData': Illegal constructor"); };
    iface('NavigatorUAData', NavigatorUAData, null);
    if (global.__cyberSecureOnly) global.__cyberSecureOnly.push('NavigatorUAData');
    var UP = NavigatorUAData.prototype;
    var ua = function () { try { return String(global.navigator.userAgent); } catch (e) { return ''; } };
    var major = function () { var m = /Chrome\/(\d+)/.exec(ua()); return m ? m[1] : '0'; };
    var full = function () { var m = /Chrome\/([\d.]+)/.exec(ua()); return m ? m[1] : '0.0.0.0'; };
    var plat = function () { var u = ua(); return /Windows/.test(u) ? 'Windows' : /Mac OS X/.test(u) ? 'macOS' : /Android/.test(u) ? 'Android' : /Linux/.test(u) ? 'Linux' : ''; };
    /* (as the sec-ch-ua header the document's request sends, page_engine.c: the same brands, order and GREASE brand) */
    /* (the browser's own brand, from its token in the user agent, then the engine compatibility it claims) */
    var own = function () { var m = /CyberBrowser\/([\d.]+)/.exec(ua()); return m ? m[1] : '0'; };
    var brandList = function (ver) { return [{ brand: 'CyberBrowser', version: ver ? own() : own().split('.')[0] }, { brand: 'Chromium', version: ver || major() }, { brand: 'Not.A/Brand', version: ver ? '24.0.0.0' : '24' }]; };
    var frozen = null;
    var brandsFrozen = function () {
        if (!frozen) frozen = Object.freeze(brandList().map(function (b) { return Object.freeze(b); }));
        return frozen;
    };
    var chk2 = function (o) { if (!UA.has(o)) throw TE('Illegal invocation'); };
    getter(UP, 'brands', function () { chk2(this); return brandsFrozen(); });
    getter(UP, 'mobile', function () { chk2(this); return /Mobile|Android/.test(ua()); });
    getter(UP, 'platform', function () { chk2(this); return plat(); });
    method(UP, 'getHighEntropyValues', 1, function getHighEntropyValues(hints) {
        try {
            chk2(this);
            if (arguments.length < 1) throw TE("Failed to execute 'getHighEntropyValues' on 'NavigatorUAData': 1 argument required, but only 0 present.");
            if (hints === null || typeof hints !== 'object' || typeof hints[Symbol.iterator] !== 'function') throw TE("Failed to execute 'getHighEntropyValues' on 'NavigatorUAData': The provided value cannot be converted to a sequence.");
            var list = Array.from(hints, String), o = { brands: brandList(), mobile: this.mobile, platform: plat() };
            var vals = { architecture: 'x86', bitness: '64', formFactors: ['Desktop'], fullVersionList: brandList(full()), model: '',
                         platformVersion: plat() === 'Windows' ? '10.0.0' : '', uaFullVersion: full(), wow64: false };
            list.forEach(function (h) { if (Object.prototype.hasOwnProperty.call(vals, h)) o[h] = vals[h]; });
            return P.resolve(o);
        } catch (e) { return P.reject(e); }
    });
    method(UP, 'toJSON', 0, function toJSON() { chk2(this); return { brands: brandList(), mobile: this.mobile, platform: plat() }; });
    var uad = null;
    navGetter('userAgentData', function () { if (!uad) { uad = Object.create(UP); UA.add(uad); } return uad; });
    if (global.__cyberSecureOnly) global.__cyberSecureOnly.push([Nav.prototype, 'userAgentData']);
}
})(typeof globalThis !== 'undefined' ? globalThis : this, typeof window !== 'undefined' ? window : undefined);
