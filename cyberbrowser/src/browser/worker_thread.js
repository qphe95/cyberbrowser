/* worker_thread.js - the global scope of a dedicated worker run on a thread of
 * its own (worker_thread.c, WORKER_THREADS_DESIGN.md).
 *
 * The worker's runtime is its own: none of the page's APIs are here, only
 * what this file makes and a few natives (__wt*) that touch nothing of the
 * page's.  worker_thread.c runs the script only when it uses nothing else
 * (worker_thread_eligible); others still run on the page's thread.
 *
 * Messages are the page's wire format (platform_api.js wire / unwire) as
 * JSON, ArrayBuffers beside it as bytes ({ abx: n } names the nth). */
(function (g, url, name) {
    'use strict';
    var N = {
        post: g.__wtPost, print: g.__wtPrint, now: g.__wtNow, random: g.__wtRandom,
        error: g.__wtError, close: g.__wtClose
    };
    ['__wtPost', '__wtPrint', '__wtNow', '__wtRandom', '__wtError', '__wtClose'].forEach(function (k) { delete g[k]; });
    var def = function (o, k, v) { Object.defineProperty(o, k, { value: v, writable: true, configurable: true }); };

    /* ---- events ---- */
    class Event {
        constructor(type, init) {
            if (arguments.length < 1) throw new TypeError("Failed to construct 'Event': 1 argument required, but only 0 present.");
            init = init || {};
            def(this, '__t', String(type));
            this.bubbles = !!init.bubbles; this.cancelable = !!init.cancelable; this.composed = !!init.composed;
            this.defaultPrevented = false; this.target = null; this.currentTarget = null; this.eventPhase = 0;
            this.timeStamp = N.now(); this.isTrusted = false;
            def(this, '__stop', false);
        }
        get type() { return this.__t; }
        preventDefault() { if (this.cancelable) this.defaultPrevented = true; }
        stopPropagation() { }
        stopImmediatePropagation() { this.__stop = true; }
        composedPath() { return this.target ? [this.target] : []; }
    }
    class MessageEvent extends Event {
        constructor(type, init) { super(type, init); init = init || {}; this.data = init.data === undefined ? null : init.data;
            this.origin = init.origin || ''; this.lastEventId = init.lastEventId || ''; this.source = init.source || null; this.ports = init.ports || []; }
    }
    class ErrorEvent extends Event {
        constructor(type, init) { super(type, init); init = init || {}; this.message = init.message || ''; this.filename = init.filename || '';
            this.lineno = init.lineno | 0; this.colno = init.colno | 0; this.error = init.error === undefined ? null : init.error; }
    }
    class EventTarget {
        constructor() { def(this, '__l', Object.create(null)); }
        addEventListener(type, cb, opts) {
            if (!cb) return;
            var l = this.__l || (def(this, '__l', Object.create(null)), this.__l);
            var list = l[type] || (l[type] = []);
            var capture = typeof opts === 'boolean' ? opts : !!(opts && opts.capture);
            for (var i = 0; i < list.length; i++) if (list[i].cb === cb && list[i].capture === capture) return;
            list.push({ cb: cb, capture: capture, once: !!(opts && typeof opts === 'object' && opts.once) });
        }
        removeEventListener(type, cb, opts) {
            var list = this.__l && this.__l[type];
            if (!list) return;
            var capture = typeof opts === 'boolean' ? opts : !!(opts && opts.capture);
            for (var i = 0; i < list.length; i++) if (list[i].cb === cb && list[i].capture === capture) { list.splice(i, 1); return; }
        }
        dispatchEvent(e) {
            e.target = e.currentTarget = this; e.eventPhase = 2;
            var h = this['on' + e.type];
            var list = (this.__l && this.__l[e.type] || []).slice();
            if (typeof h === 'function') list.unshift({ cb: h, attr: true });
            for (var i = 0; i < list.length && !e.__stop; i++) {
                var x = list[i];
                if (x.once) this.removeEventListener(e.type, x.cb, x.capture);
                try {
                    if (typeof x.cb === 'function') x.cb.call(this, e);
                    else if (x.cb && typeof x.cb.handleEvent === 'function') x.cb.handleEvent(e);
                } catch (err) { reportError(err); }
            }
            e.currentTarget = null; e.eventPhase = 0;
            return !e.defaultPrevented;
        }
    }
    class DOMException extends Error {
        constructor(message, name) { super(message === undefined ? '' : String(message)); def(this, 'name', name === undefined ? 'Error' : String(name)); }
    }

    /* ---- the global ---- */
    var WGS = function WorkerGlobalScope() { throw new TypeError('Illegal constructor'); };
    WGS.prototype = Object.create(EventTarget.prototype);
    var DWGS = function DedicatedWorkerGlobalScope() { throw new TypeError('Illegal constructor'); };
    DWGS.prototype = Object.create(WGS.prototype);
    Object.defineProperty(DWGS.prototype, Symbol.toStringTag, { value: 'DedicatedWorkerGlobalScope', configurable: true });
    Object.setPrototypeOf(g, DWGS.prototype);
    def(g, '__l', Object.create(null));
    [['Event', Event], ['MessageEvent', MessageEvent], ['ErrorEvent', ErrorEvent], ['EventTarget', EventTarget], ['DOMException', DOMException],
     ['WorkerGlobalScope', WGS], ['DedicatedWorkerGlobalScope', DWGS]].forEach(function (p) { def(g, p[0], p[1]); });
    def(g, 'self', g);
    def(g, 'name', name || '');
    ['onmessage', 'onmessageerror', 'onerror', 'onunhandledrejection', 'onrejectionhandled'].forEach(function (k) { def(g, k, null); });

    var loc = (function (u) {
        var m = /^([a-z][a-z0-9+.-]*:)(?:\/\/([^/?#]*))?([^?#]*)(\?[^#]*)?(#.*)?$/i.exec(u) || [];
        var host = m[2] || '', hm = /^(.*?)(?::(\d+))?$/.exec(host);
        var o = { href: u, protocol: m[1] || '', host: host, hostname: hm ? hm[1] : host, port: hm && hm[2] || '',
                  pathname: m[3] || '', search: m[4] || '', hash: m[5] || '' };
        o.origin = /^(https?|wss?|ftp):$/i.test(o.protocol) ? o.protocol + '//' + o.host : 'null';
        o.toString = function () { return u; };
        return o;
    })(String(url));
    def(g, 'location', loc);
    def(g, 'origin', loc.origin);
    def(g, 'isSecureContext', /^https:/.test(url) || /^https?:\/\/(localhost|127\.0\.0\.1)/.test(url));
    def(g, 'navigator', { userAgent: g.__wtUA || '', language: 'en-US', languages: ['en-US', 'en'], onLine: true,
                          hardwareConcurrency: g.__wtCores || 4, platform: 'Win32', appName: 'Netscape', product: 'Gecko' });
    delete g.__wtUA; delete g.__wtCores;

    /* ---- console, performance, crypto, base64, text ---- */
    var fmt = function (a) {
        return Array.prototype.map.call(a, function (x) {
            if (typeof x === 'string') return x;
            if (x instanceof Error) return x.name + ': ' + x.message;
            try { return typeof x === 'object' && x !== null ? JSON.stringify(x) : String(x); } catch (e) { return String(x); }
        }).join(' ');
    };
    var con = {};
    ['log', 'info', 'debug', 'trace'].forEach(function (k) { con[k] = function () { N.print(0, fmt(arguments)); }; });
    ['warn'].forEach(function (k) { con[k] = function () { N.print(1, fmt(arguments)); }; });
    con.error = function () { N.print(2, fmt(arguments)); };
    con.assert = function (ok) { if (!ok) N.print(2, 'Assertion failed: ' + fmt(Array.prototype.slice.call(arguments, 1))); };
    ['group', 'groupCollapsed', 'groupEnd', 'time', 'timeEnd', 'timeLog', 'count', 'countReset', 'table', 'dir', 'dirxml', 'clear', 'profile', 'profileEnd'].forEach(function (k) { con[k] = function () { }; });
    def(g, 'console', con);
    var t0 = N.now();
    def(g, 'performance', { now: function () { return N.now() - t0; }, timeOrigin: Date.now() - (N.now() - t0),
        mark: function () { }, measure: function () { }, getEntriesByName: function () { return []; }, getEntriesByType: function () { return []; },
        clearMarks: function () { }, clearMeasures: function () { } });
    def(g, 'crypto', {
        getRandomValues: function (a) {
            if (!ArrayBuffer.isView(a) || a instanceof Float32Array || a instanceof Float64Array) throw new DOMException('The provided ArrayBufferView is of type that is not an integer array.', 'TypeMismatchError');
            if (a.byteLength > 65536) throw new DOMException('The ArrayBufferView\'s byte length exceeds 65536.', 'QuotaExceededError');
            N.random(new Uint8Array(a.buffer, a.byteOffset, a.byteLength));
            return a;
        },
        randomUUID: function () {
            var b = new Uint8Array(16); N.random(b); b[6] = b[6] & 15 | 64; b[8] = b[8] & 63 | 128;
            var h = Array.prototype.map.call(b, function (x) { return (x + 256).toString(16).slice(1); }).join('');
            return h.slice(0, 8) + '-' + h.slice(8, 12) + '-' + h.slice(12, 16) + '-' + h.slice(16, 20) + '-' + h.slice(20);
        }
    });
    var B64 = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
    def(g, 'btoa', function btoa(s) {
        s = String(s);
        var out = '', i;
        for (i = 0; i < s.length; i++) if (s.charCodeAt(i) > 255) throw new DOMException("Failed to execute 'btoa': The string to be encoded contains characters outside of the Latin1 range.", 'InvalidCharacterError');
        for (i = 0; i < s.length; i += 3) {
            var a = s.charCodeAt(i), b = s.charCodeAt(i + 1), c = s.charCodeAt(i + 2);
            out += B64[a >> 2] + B64[(a & 3) << 4 | (b >> 4)] + (i + 1 < s.length ? B64[(b & 15) << 2 | (c >> 6)] : '=') + (i + 2 < s.length ? B64[c & 63] : '=');
        }
        return out;
    });
    def(g, 'atob', function atob(s) {
        s = String(s).replace(/[\t\n\f\r ]/g, '');
        if (s.length % 4 === 0) s = s.replace(/==?$/, '');
        if (s.length % 4 === 1 || /[^A-Za-z0-9+/]/.test(s)) throw new DOMException("Failed to execute 'atob': The string to be decoded is not correctly encoded.", 'InvalidCharacterError');
        var out = '', bits = 0, n = 0;
        for (var i = 0; i < s.length; i++) {
            bits = bits << 6 | B64.indexOf(s[i]); n += 6;
            if (n >= 8) { n -= 8; out += String.fromCharCode(bits >> n & 255); }
        }
        return out;
    });
    class TextEncoder {
        get encoding() { return 'utf-8'; }
        encode(s) {
            s = s === undefined ? '' : String(s);
            var out = new Uint8Array(s.length * 3), n = 0;
            for (var i = 0; i < s.length; i++) {
                var c = s.charCodeAt(i);
                if (c >= 0xd800 && c < 0xdc00 && i + 1 < s.length) { var d = s.charCodeAt(i + 1); if (d >= 0xdc00 && d < 0xe000) { c = 0x10000 + ((c - 0xd800) << 10) + (d - 0xdc00); i++; } else c = 0xfffd; }
                else if (c >= 0xd800 && c < 0xe000) c = 0xfffd;
                if (c < 0x80) out[n++] = c;
                else if (c < 0x800) { out[n++] = 0xc0 | c >> 6; out[n++] = 0x80 | c & 63; }
                else if (c < 0x10000) { out[n++] = 0xe0 | c >> 12; out[n++] = 0x80 | c >> 6 & 63; out[n++] = 0x80 | c & 63; }
                else { out[n++] = 0xf0 | c >> 18; out[n++] = 0x80 | c >> 12 & 63; out[n++] = 0x80 | c >> 6 & 63; out[n++] = 0x80 | c & 63; }
            }
            return out.slice(0, n);
        }
        encodeInto(s, dst) { var b = this.encode(s), n = Math.min(b.length, dst.length); dst.set(b.subarray(0, n)); return { read: String(s).length, written: n }; }
    }
    class TextDecoder {
        constructor(label, opts) {
            var l = label === undefined ? 'utf-8' : String(label).trim().toLowerCase();
            if (l === 'utf8' || l === 'unicode-1-1-utf-8') l = 'utf-8';
            if (l === 'latin1' || l === 'ascii' || l === 'us-ascii' || l === 'iso-8859-1') l = 'windows-1252';
            if (l === 'utf-16') l = 'utf-16le';
            if (['utf-8', 'utf-16le', 'windows-1252'].indexOf(l) < 0) throw new RangeError("Failed to construct 'TextDecoder': The encoding label provided ('" + label + "') is invalid.");
            def(this, '__e', l); def(this, '__fatal', !!(opts && opts.fatal)); def(this, '__bom', !(opts && opts.ignoreBOM));
        }
        get encoding() { return this.__e; }
        get fatal() { return this.__fatal; }
        get ignoreBOM() { return !this.__bom; }
        decode(input) {
            if (input === undefined) return '';
            var b = input instanceof ArrayBuffer ? new Uint8Array(input) : new Uint8Array(input.buffer, input.byteOffset, input.byteLength);
            var parts = [], CH = 8192, i = 0, s = '';
            if (this.__e === 'windows-1252') { for (; i < b.length; i += CH) parts.push(String.fromCharCode.apply(null, b.subarray(i, i + CH))); return parts.join(''); }
            if (this.__e === 'utf-16le') {
                if (this.__bom && b[0] === 0xff && b[1] === 0xfe) i = 2;
                var u = []; for (; i + 1 < b.length; i += 2) u.push(b[i] | b[i + 1] << 8);
                for (var k = 0; k < u.length; k += CH) parts.push(String.fromCharCode.apply(null, u.slice(k, k + CH)));
                return parts.join('');
            }
            if (this.__bom && b[0] === 0xef && b[1] === 0xbb && b[2] === 0xbf) i = 3;
            var cps = [];
            var bad = (function (self) { return function () { if (self.__fatal) throw new TypeError("Failed to execute 'decode' on 'TextDecoder': The encoded data was not valid."); cps.push(0xfffd); }; })(this);
            while (i < b.length) {
                var c = b[i];
                if (c < 0x80) { cps.push(c); i++; }
                else {
                    var need = c >= 0xf0 && c <= 0xf4 ? 3 : c >= 0xe0 ? 2 : c >= 0xc2 && c < 0xe0 ? 1 : -1;
                    if (need < 0) { bad(); i++; continue; }
                    var cp = c & (need === 1 ? 31 : need === 2 ? 15 : 7), j = 1, lo = 0x80, hi = 0xbf;
                    if (c === 0xe0) lo = 0xa0; else if (c === 0xed) hi = 0x9f; else if (c === 0xf0) lo = 0x90; else if (c === 0xf4) hi = 0x8f;
                    for (; j <= need; j++) {
                        var x = b[i + j];
                        if (x === undefined || x < lo || x > hi) break;
                        cp = cp << 6 | x & 63; lo = 0x80; hi = 0xbf;
                    }
                    if (j <= need) { bad(); i += j; continue; }
                    i += need + 1;
                    if (cp >= 0x10000) { cp -= 0x10000; cps.push(0xd800 + (cp >> 10), 0xdc00 + (cp & 1023)); } else cps.push(cp);
                }
                if (cps.length >= CH) { parts.push(String.fromCharCode.apply(null, cps)); cps = []; }
            }
            parts.push(String.fromCharCode.apply(null, cps));
            return parts.join('');
        }
    }
    def(g, 'TextEncoder', TextEncoder);
    def(g, 'TextDecoder', TextDecoder);

    /* ---- errors ---- */
    var reportError = function (err) {
        var msg = err instanceof Error ? 'Uncaught ' + err.name + ': ' + err.message : 'Uncaught ' + String(err);
        var file = '', line = 0, col = 0;
        var st = err && err.stack ? String(err.stack) : '';
        var m = /\((.*?):(\d+)(?::(\d+))?\)/.exec(st) || /at (\S+?):(\d+)(?::(\d+))?/.exec(st);
        if (m) { file = m[1]; line = +m[2]; col = +(m[3] || 0); }
        var ev = new ErrorEvent('error', { message: msg, filename: file, lineno: line, colno: col, error: err, cancelable: true });
        var handled = false;
        try { handled = !g.dispatchEvent(ev); } catch (e) { }
        if (!handled) { N.print(2, msg + (st ? '\n' + st : '')); N.error(msg, file, line, col); }
    };
    def(g, 'reportError', reportError);

    /* ---- timers (worker_thread.c asks __wtTick for the next due time) ---- */
    var timers = new Map(), nextId = 1, closing = false;
    var addTimer = function (fn, ms, args, repeat) {
        var id = nextId++;
        ms = +ms; if (!(ms > 0)) ms = 0;
        timers.set(id, { fn: fn, at: N.now() + ms, ms: ms, args: args, repeat: repeat });
        return id;
    };
    def(g, 'setTimeout', function setTimeout(fn, ms) { return closing ? 0 : addTimer(fn, ms, Array.prototype.slice.call(arguments, 2), false); });
    def(g, 'setInterval', function setInterval(fn, ms) { return closing ? 0 : addTimer(fn, ms, Array.prototype.slice.call(arguments, 2), true); });
    def(g, 'clearTimeout', function clearTimeout(id) { timers.delete(+id); });
    def(g, 'clearInterval', function clearInterval(id) { timers.delete(+id); });
    if (typeof g.queueMicrotask !== 'function')
        def(g, 'queueMicrotask', function queueMicrotask(cb) { if (typeof cb !== 'function') throw new TypeError("Failed to execute 'queueMicrotask': parameter 1 is not of type 'Function'."); Promise.resolve().then(function () { try { cb(); } catch (e) { reportError(e); } }); });
    var raf = new Map(), rafId = 1;
    def(g, 'requestAnimationFrame', function requestAnimationFrame(cb) { var id = rafId++; raf.set(id, addTimer(function () { raf.delete(id); cb(performance.now()); }, 16, [], false)); return id; });
    def(g, 'cancelAnimationFrame', function cancelAnimationFrame(id) { var t = raf.get(id); if (t) { timers.delete(t); raf.delete(id); } });
    def(g, '__wtTick', function () {
        if (closing) return -1;
        var now = N.now(), next = -1, due = [];
        timers.forEach(function (t, id) { if (t.at <= now) due.push([t.at, id]); });
        due.sort(function (a, b) { return a[0] - b[0] || a[1] - b[1]; });
        for (var i = 0; i < due.length && !closing; i++) {
            var id = due[i][1], t = timers.get(id);
            if (!t) continue;
            if (t.repeat) t.at = N.now() + Math.max(t.ms, 1); else timers.delete(id);
            try { if (typeof t.fn === 'function') t.fn.apply(g, t.args); else (0, eval)(String(t.fn)); } catch (e) { reportError(e); }
            break;   /* (one task a turn: microtasks and messages between) */
        }
        if (closing) return -1;
        now = N.now();
        timers.forEach(function (t) { var d = Math.max(0, t.at - now); if (next < 0 || d < next) next = d; });
        return next;
    });

    /* ---- messages ---- */
    var ERROR_NAMES = ['Error', 'EvalError', 'RangeError', 'ReferenceError', 'SyntaxError', 'TypeError', 'URIError'];
    var VIEWS = ['Int8Array', 'Uint8Array', 'Uint8ClampedArray', 'Int16Array', 'Uint16Array', 'Int32Array', 'Uint32Array', 'Float32Array', 'Float64Array', 'BigInt64Array', 'BigUint64Array', 'DataView', 'Float16Array'];
    var cloneError = function (what) { return new DOMException("Failed to execute 'postMessage' on 'DedicatedWorkerGlobalScope': " + (typeof what === 'string' ? what : String(what)) + ' could not be cloned.', 'DataCloneError'); };
    var wire = function (v, seen, bufs) {
        switch (typeof v) {
        case 'undefined': return { u: 1 };
        case 'boolean': case 'string': return v;
        case 'number':
            if (v !== v) return { n: 'NaN' };
            if (v === Infinity) return { n: 'Infinity' };
            if (v === -Infinity) return { n: '-Infinity' };
            if (v === 0 && 1 / v < 0) return { n: '-0' };
            return v;
        case 'bigint': return { b: String(v) };
        case 'symbol': case 'function': throw cloneError(typeof v === 'symbol' ? v.toString() : 'function');
        }
        if (v === null) return null;
        if (seen.has(v)) return { r: seen.get(v) };
        var id = seen.size, kind = Object.prototype.toString.call(v).slice(8, -1);
        seen.set(v, id);
        if (Array.isArray(v)) {
            var items = [];
            Object.keys(v).forEach(function (k) { items.push([/^\d+$/.test(k) ? +k : k, wire(v[k], seen, bufs)]); });
            return { i: id, a: v.length, p: items };
        }
        if (v instanceof DOMException) return { i: id, x: v.name, msg: v.message };
        switch (kind) {
        case 'Date': return { i: id, d: v.getTime() };
        case 'RegExp': return { i: id, re: v.source, f: v.flags };
        case 'Boolean': case 'Number': case 'String': case 'BigInt': return { i: id, w: kind, v: wire(v.valueOf(), new Map(), bufs) };
        case 'ArrayBuffer': bufs.push(v); return { i: id, abx: bufs.length - 1 };
        case 'Map': { var m = []; v.forEach(function (x, k) { m.push([wire(k, seen, bufs), wire(x, seen, bufs)]); }); return { i: id, m: m }; }
        case 'Set': { var e = []; v.forEach(function (x) { e.push(wire(x, seen, bufs)); }); return { i: id, s: e }; }
        case 'Error': {
            var md = Object.getOwnPropertyDescriptor(v, 'message');
            var ew = { i: id, e: ERROR_NAMES.indexOf(v.name) >= 0 ? v.name : 'Error', st: v.stack === undefined ? '' : String(v.stack) };
            if (md && 'value' in md) ew.msg = String(md.value);
            return ew;
        }
        }
        if (VIEWS.indexOf(kind) >= 0) return { i: id, vw: kind, buf: wire(v.buffer, seen, bufs), o: v.byteOffset, l: kind === 'DataView' ? v.byteLength : v.length };
        if (kind !== 'Object' && kind !== 'Arguments') throw cloneError(kind);
        var props = [];
        Object.keys(v).forEach(function (k) { props.push([k, wire(v[k], seen, bufs)]); });
        return { i: id, o: props };
    };
    var unwire = function (w, made, bufs) {
        if (w === null || typeof w !== 'object') return w;
        if (w.u) return undefined;
        if (w.n !== undefined) return w.n === 'NaN' ? NaN : w.n === '-0' ? -0 : w.n === 'Infinity' ? Infinity : -Infinity;
        if (w.b !== undefined) return BigInt(w.b);
        if (w.r !== undefined) return made[w.r];
        var v;
        if (w.a !== undefined) { v = made[w.i] = new Array(w.a); w.p.forEach(function (e) { v[e[0]] = unwire(e[1], made, bufs); }); }
        else if (w.o !== undefined && w.vw === undefined) { v = made[w.i] = {}; w.o.forEach(function (e) { Object.defineProperty(v, e[0], { value: unwire(e[1], made, bufs), writable: true, enumerable: true, configurable: true }); }); }
        else if (w.d !== undefined) v = made[w.i] = new Date(w.d);
        else if (w.re !== undefined) v = made[w.i] = new RegExp(w.re, w.f);
        else if (w.w !== undefined) v = made[w.i] = Object(unwire(w.v, [], bufs));
        else if (w.abx !== undefined) v = made[w.i] = bufs[w.abx];
        else if (w.ab !== undefined) v = made[w.i] = new Uint8Array(w.ab).buffer;
        else if (w.m !== undefined) { v = made[w.i] = new Map(); w.m.forEach(function (e) { v.set(unwire(e[0], made, bufs), unwire(e[1], made, bufs)); }); }
        else if (w.s !== undefined) { v = made[w.i] = new Set(); w.s.forEach(function (e) { v.add(unwire(e, made, bufs)); }); }
        else if (w.x !== undefined) v = made[w.i] = new DOMException(w.msg, w.x);
        else if (w.e !== undefined) { v = made[w.i] = w.msg === undefined ? new g[w.e]() : new g[w.e](w.msg); if (w.st) Object.defineProperty(v, 'stack', { value: w.st, writable: true, configurable: true }); }
        else if (w.vw !== undefined) { var buf = unwire(w.buf, made, bufs); v = made[w.i] = new g[w.vw](buf, w.o, w.l); }
        else if (w.bl !== undefined) v = made[w.i] = { size: w.bl.length, type: w.t || '' };
        return v;
    };
    def(g, 'structuredClone', function structuredClone(v) {
        var bufs = [], w = wire(v, new Map(), bufs);
        return unwire(JSON.parse(JSON.stringify(w)), [], bufs.map(function (b) { return b.slice(0); }));
    });
    def(g, 'postMessage', function postMessage(m) {
        if (arguments.length < 1) throw new TypeError("Failed to execute 'postMessage' on 'DedicatedWorkerGlobalScope': 1 argument required, but only 0 present.");
        if (closing) return;
        var bufs = [];
        N.post(JSON.stringify(wire(m, new Map(), bufs)), bufs);
    });
    def(g, 'close', function close() {
        if (closing) return;
        closing = true;
        timers.clear();
        N.close();
    });
    def(g, '__wtDeliver', function (json, bufs) {
        if (closing) return;
        var d;
        try { d = unwire(JSON.parse(json), [], bufs); }
        catch (e) { g.dispatchEvent(new MessageEvent('messageerror', { data: null })); return; }
        g.dispatchEvent(new MessageEvent('message', { data: d }));
    });
    def(g, '__wtReport', reportError);
    def(g, 'importScripts', function importScripts() {
        throw new DOMException("Failed to execute 'importScripts' on 'WorkerGlobalScope': not available here.", 'NetworkError');
    });
})
