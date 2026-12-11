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
        error: g.__wtError, close: g.__wtClose, http: g.__wtHttp, eval: g.__wtEval, decode: g.__wtDecode, wasm: g.__wtWasm
    };
    ['__wtPost', '__wtPrint', '__wtNow', '__wtRandom', '__wtError', '__wtClose', '__wtHttp', '__wtEval', '__wtDecode', '__wtWasm'].forEach(function (k) { delete g[k]; });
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
        /* (a blob: URL's origin is its creator's, the URL inside it) */
        var bm = /^blob:((?:https?|wss?|ftp):\/\/[^/?#]*)/i.exec(u);
        if (bm) o.origin = bm[1].toLowerCase();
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
    /* ---- fetch and importScripts (worker_thread.c __wtHttp: the network's, redirects followed) ---- */
    var isObj = function (x) { return (typeof x === 'object' && x !== null) || typeof x === 'function'; };
    var utf8 = function (s) { return new TextEncoder().encode(s); };
    var unutf8 = function (b) { return new TextDecoder().decode(b); };
    var latin1 = function (b) { var s = ''; for (var i = 0; i < b.length; i += 8192) s += String.fromCharCode.apply(null, b.subarray(i, Math.min(b.length, i + 8192))); return s; };
    var originOf = function (u) {
        var m = /^(https?|wss?|ftp):\/\/([^/?#]*)/i.exec(u);
        if (m) {
            var host = m[2].replace(/^[^@]*@/, '').toLowerCase(), sch = m[1].toLowerCase();
            if ((sch === 'https' && /:443$/.test(host)) || (sch === 'http' && /:80$/.test(host))) host = host.replace(/:\d+$/, '');
            return sch + '://' + host;
        }
        m = /^blob:(.*)$/i.exec(u);
        return m ? originOf(m[1]) : 'null';
    };
    /* (the URL parser's resolution, enough for the URLs a worker asks for: absolute ones, and relative ones against a
     * hierarchical base; a blob: or data: worker's base is opaque, so only absolute ones parse there, as in browsers) */
    var resolve = function (u, base) {
        u = String(u).replace(/^[\s\u0000-\u001f]+|[\s\u0000-\u001f]+$/g, '').replace(/[\t\n\r]/g, '');
        if (/^[a-z][a-z0-9+.-]*:/i.test(u)) {
            var am = /^(https?):(?!\/\/)(.*)$/i.exec(u);
            return am ? resolve(am[2], /^[a-z]+:\/\//i.test(base) && base.slice(0, am[1].length).toLowerCase() === am[1].toLowerCase() ? base : am[1] + '://') : u;
        }
        var bm = /^([a-z][a-z0-9+.-]*:)\/\/([^/?#]*)([^?#]*)(\?[^#]*)?/i.exec(base);
        if (!bm) {
            if (u.charAt(0) === '#' && base) return base.replace(/#.*$/, '') + u;
            throw new TypeError("Failed to parse URL from " + u);
        }
        var u2 = u.replace(/\\/g, '/');
        if (u2.slice(0, 2) === '//') return bm[1] + u2;
        if (u2.charAt(0) === '#') return base.replace(/#.*$/, '') + u2;
        if (u2.charAt(0) === '?') return bm[1] + '//' + bm[2] + bm[3] + u2;
        var rest = /^([^?#]*)(.*)$/.exec(u2);
        var path = rest[1].charAt(0) === '/' ? rest[1] : bm[3].replace(/[^/]*$/, '') + rest[1];
        if (!path) path = bm[3] || '/';
        var out = [];
        path.split('/').forEach(function (seg, i, a) {
            if (seg === '..' || /^\.%2e$|^%2e\.$|^%2e%2e$/i.test(seg)) { if (out.length > 1) out.pop(); if (i === a.length - 1) out.push(''); }
            else if (seg === '.' || /^%2e$/i.test(seg)) { if (i === a.length - 1) out.push(''); }
            else out.push(seg);
        });
        var p = out.join('/');
        if (p.charAt(0) !== '/') p = '/' + p;
        return bm[1] + '//' + bm[2] + p + rest[2];
    };
    var baseUrl = String(url);

    /* Headers (Fetch 5.2): a list of name/value, combined on get; names compared lowercase */
    var normValue = function (v) { return String(v).replace(/^[\t\n\r ]+|[\t\n\r ]+$/g, ''); };
    var checkName = function (n) {
        n = String(n);
        if (!/^[!#$%&'*+\-.^_`|~0-9A-Za-z]+$/.test(n)) throw new TypeError("Failed to execute on 'Headers': Invalid name");
        return n;
    };
    class Headers {
        constructor(init) {
            def(this, '__h', []);
            def(this, '__guard', '');
            if (init === undefined || init === null) return;
            if (init instanceof Headers) { var self = this; init.__h.forEach(function (p) { self.__h.push([p[0], p[1]]); }); return; }
            if (!isObj(init)) throw new TypeError("Failed to construct 'Headers': The provided value is not of type '(record<ByteString, ByteString> or sequence<sequence<ByteString>>)'.");
            if (typeof init[Symbol.iterator] === 'function') {
                for (var pair of init) {
                    var a = Array.from(pair);
                    if (a.length !== 2) throw new TypeError("Failed to construct 'Headers': Invalid value");
                    this.append(a[0], a[1]);
                }
            } else Object.keys(init).forEach(function (k) { this.append(k, init[k]); }, this);
        }
        append(n, v) {
            if (this.__guard === 'immutable') throw new TypeError("Failed to execute 'append' on 'Headers': Headers are immutable");
            this.__h.push([checkName(n), normValue(v)]);
        }
        delete(n) {
            if (this.__guard === 'immutable') throw new TypeError("Failed to execute 'delete' on 'Headers': Headers are immutable");
            var l = checkName(n).toLowerCase();
            def(this, '__h', this.__h.filter(function (p) { return p[0].toLowerCase() !== l; }));
        }
        get(n) {
            var l = checkName(n).toLowerCase(), vs = [];
            this.__h.forEach(function (p) { if (p[0].toLowerCase() === l) vs.push(p[1]); });
            return vs.length ? vs.join(', ') : null;
        }
        getSetCookie() { return this.__h.filter(function (p) { return p[0].toLowerCase() === 'set-cookie'; }).map(function (p) { return p[1]; }); }
        has(n) { var l = checkName(n).toLowerCase(); return this.__h.some(function (p) { return p[0].toLowerCase() === l; }); }
        set(n, v) {
            if (this.__guard === 'immutable') throw new TypeError("Failed to execute 'set' on 'Headers': Headers are immutable");
            var l = checkName(n).toLowerCase(), done = false, out = [];
            v = normValue(v);
            this.__h.forEach(function (p) {
                if (p[0].toLowerCase() !== l) out.push(p);
                else if (!done) { out.push([p[0], v]); done = true; }
            });
            if (!done) out.push([String(n), v]);
            def(this, '__h', out);
        }
        __sorted() {
            var names = [], seen = Object.create(null), self = this;
            this.__h.forEach(function (p) { var l = p[0].toLowerCase(); if (!seen[l]) { seen[l] = 1; names.push(l); } });
            names.sort();
            var out = [];
            names.forEach(function (l) {
                if (l === 'set-cookie') self.getSetCookie().forEach(function (v) { out.push([l, v]); });
                else out.push([l, self.get(l)]);
            });
            return out;
        }
        forEach(cb, thisArg) { this.__sorted().forEach(function (p) { cb.call(thisArg, p[1], p[0], this); }, this); }
        entries() { return this.__sorted()[Symbol.iterator](); }
        keys() { return this.__sorted().map(function (p) { return p[0]; })[Symbol.iterator](); }
        values() { return this.__sorted().map(function (p) { return p[1]; })[Symbol.iterator](); }
        [Symbol.iterator]() { return this.entries(); }
        get [Symbol.toStringTag]() { return 'Headers'; }
    }

    /* (a body init: its bytes and default Content-Type) */
    var extractBody = function (b) {
        if (b === undefined || b === null) return null;
        if (b instanceof ArrayBuffer) return { bytes: new Uint8Array(b.slice(0)), type: null };
        if (ArrayBuffer.isView(b)) return { bytes: new Uint8Array(b.buffer.slice(b.byteOffset, b.byteOffset + b.byteLength)), type: null };
        if (b && b.__bodyBytes) return { bytes: b.__bodyBytes, type: b.__bodyType !== undefined ? b.__bodyType : b.type || null };
        return { bytes: utf8(String(b)), type: 'text/plain;charset=UTF-8' };
    };
    var bodyMixin = function (C) {
        var consume = function (o) {
            if (o.__used) return Promise.reject(new TypeError("Failed to execute on '" + C.name + "': body stream already read"));
            if (o.__bytes) def(o, '__used', true);
            return Promise.resolve(o.__bytes || new Uint8Array(0));
        };
        Object.defineProperty(C.prototype, 'bodyUsed', { get: function () { return !!this.__used; }, configurable: true });
        Object.defineProperty(C.prototype, 'body', { get: function () { return null; }, configurable: true });
        C.prototype.arrayBuffer = function () { return consume(this).then(function (b) { return b.buffer.slice(b.byteOffset, b.byteOffset + b.byteLength); }); };
        C.prototype.bytes = function () { return consume(this).then(function (b) { return new Uint8Array(b); }); };
        C.prototype.text = function () { return consume(this).then(unutf8); };
        C.prototype.json = function () { return consume(this).then(function (b) { return JSON.parse(unutf8(b)); }); };
        C.prototype.blob = function () { var o = this; return consume(this).then(function (b) { return blobOf(b.slice(), mimeLower(o.headers.get('content-type') || '')); }); };
        C.prototype.formData = function () { return Promise.reject(new TypeError("Failed to execute 'formData' on '" + C.name + "': FormData is not available here")); };
    };

    class Request {
        constructor(input, init) {
            init = init || {};
            var src = input instanceof Request ? input : null;
            var u = src ? src.url : resolve(input, baseUrl);
            if (/^[a-z][a-z0-9+.-]*:\/\/[^/?#]*@/i.test(u)) throw new TypeError("Failed to construct 'Request': Request cannot be constructed from a URL that includes credentials: " + u);
            var method = init.method !== undefined ? String(init.method) : src ? src.method : 'GET';
            if (/^(get|head|post|put|delete|options|patch)$/i.test(method) && !/^patch$/i.test(method)) method = method.toUpperCase();
            if (/^(connect|trace|track)$/i.test(method)) throw new TypeError("Failed to construct 'Request': '" + method + "' HTTP method is unsupported.");
            def(this, 'url', u.replace(/#.*$/, ''));
            def(this, 'method', method);
            def(this, 'headers', new Headers(init.headers !== undefined ? init.headers : src ? src.headers : undefined));
            def(this, 'mode', init.mode || (src ? src.mode : 'cors'));
            def(this, 'credentials', init.credentials || (src ? src.credentials : 'same-origin'));
            def(this, 'cache', init.cache || (src ? src.cache : 'default'));
            def(this, 'redirect', init.redirect || (src ? src.redirect : 'follow'));
            def(this, 'referrer', 'about:client');
            def(this, 'referrerPolicy', init.referrerPolicy || '');
            def(this, 'integrity', init.integrity || '');
            def(this, 'keepalive', !!init.keepalive);
            def(this, 'signal', init.signal || (src ? src.signal : null));
            def(this, 'destination', '');
            var body = init.body !== undefined ? extractBody(init.body) : src && src.__bytes ? { bytes: src.__bytes, type: null } : null;
            if (body && (method === 'GET' || method === 'HEAD')) throw new TypeError("Failed to construct 'Request': Request with GET/HEAD method cannot have body.");
            if (src && init.body === undefined && src.__bytes) { if (src.__used) throw new TypeError("Failed to construct 'Request': Cannot construct a Request with a Request object that has already been used."); def(src, '__used', true); }
            def(this, '__bytes', body ? body.bytes : null);
            if (body && body.type && !this.headers.has('content-type')) this.headers.append('Content-Type', body.type);
        }
        clone() {
            if (this.__used) throw new TypeError("Failed to execute 'clone' on 'Request': Request body is already used");
            return new Request(this, this.__bytes ? { body: this.__bytes } : undefined);
        }
        get [Symbol.toStringTag]() { return 'Request'; }
    }
    bodyMixin(Request);

    class Response {
        constructor(body, init) {
            init = init || {};
            var status = init.status === undefined ? 200 : +init.status;
            if (!(status >= 200 && status <= 599)) throw new RangeError("Failed to construct 'Response': The status provided (" + status + ") is outside the range [200, 599].");
            def(this, 'status', status);
            def(this, 'statusText', init.statusText === undefined ? '' : String(init.statusText));
            def(this, 'headers', new Headers(init.headers));
            def(this, 'type', 'default');
            def(this, 'url', '');
            def(this, 'redirected', false);
            var b = extractBody(body);
            if (b && (status === 101 || status === 204 || status === 205 || status === 304)) throw new TypeError("Failed to construct 'Response': Response with null body status cannot have body");
            def(this, '__bytes', b ? b.bytes : null);
            if (b && b.type && !this.headers.has('content-type')) this.headers.append('Content-Type', b.type);
        }
        get ok() { return this.status >= 200 && this.status <= 299; }
        clone() {
            if (this.__used) throw new TypeError("Failed to execute 'clone' on 'Response': Response body is already used");
            var r = Object.create(Response.prototype);
            ['status', 'statusText', 'type', 'url', 'redirected', '__bytes'].forEach(function (k) { def(r, k, this[k]); }, this);
            def(r, 'headers', new Headers(this.headers));
            def(r.headers, '__guard', this.headers.__guard);
            return r;
        }
        static error() {
            var r = new Response(null, { status: 200 });
            def(r, 'status', 0); def(r, 'type', 'error');
            def(r.headers, '__guard', 'immutable');
            return r;
        }
        static redirect(u, status) {
            status = status === undefined ? 302 : +status;
            if ([301, 302, 303, 307, 308].indexOf(status) < 0) throw new RangeError("Failed to execute 'redirect' on 'Response': Invalid status code");
            var r = new Response(null, { status: status, headers: { Location: resolve(u, baseUrl) } });
            def(r.headers, '__guard', 'immutable');
            return r;
        }
        static json(data, init) {
            var s = JSON.stringify(data);
            if (s === undefined) throw new TypeError("Failed to execute 'json' on 'Response': The data is not JSON serializable");
            var r = new Response(s, init);
            r.headers.set('Content-Type', 'application/json');
            return r;
        }
        get [Symbol.toStringTag]() { return 'Response'; }
    }
    bodyMixin(Response);

    /* (a raw head: the last status line's code text and headers) */
    var parseHead = function (bytes) {
        var blocks = latin1(new Uint8Array(bytes)).split(/\r?\n\r?\n/).filter(function (b) { return /^HTTP\//.test(b); });
        var lines = (blocks.length ? blocks[blocks.length - 1] : '').split(/\r?\n/);
        var sm = /^HTTP\/[\d.]+\s+\d+\s*(.*)$/.exec(lines[0] || '');
        var h = new Headers();
        for (var i = 1; i < lines.length; i++) {
            var c = lines[i].indexOf(':');
            if (c > 0) { try { h.append(lines[i].slice(0, c).trim(), lines[i].slice(c + 1)); } catch (e) { } }
        }
        return { text: sm ? sm[1] : '', headers: h };
    };

    var httpPending = new Map(), httpId = 1;
    var requestHeaders = function (req, cross, cors) {
        var hs = [], has = function (n) { return req.headers.has(n); };
        req.headers.__h.forEach(function (p) {
            var l = p[0].toLowerCase();
            if (/^(accept-charset|accept-encoding|access-control-request-headers|access-control-request-method|connection|content-length|cookie|cookie2|date|dnt|expect|host|keep-alive|origin|referer|set-cookie|te|trailer|transfer-encoding|upgrade|via)$/.test(l) || /^(proxy-|sec-)/.test(l)) return;
            hs.push(p[0] + ': ' + p[1]);
        });
        if (!has('accept')) hs.push('Accept: */*');
        if ((cross && cors) || (req.method !== 'GET' && req.method !== 'HEAD')) hs.push('Origin: ' + g.origin);
        if (g.origin !== 'null') hs.push('Referer: ' + (!cross && /^https?:/i.test(baseUrl) ? baseUrl.replace(/#.*$/, '') : g.origin + '/'));
        /* (no cookies: credentials "omit", or "same-origin" across origins; else the network's jar adds them) */
        if (req.credentials === 'omit' || (cross && req.credentials !== 'include')) hs.push('Cookie:');
        return hs;
    };
    def(g, 'Headers', Headers);
    def(g, 'Request', Request);
    def(g, 'Response', Response);
    def(g, 'fetch', function fetch(input, init) {
        var req;
        try { req = new Request(input, init); } catch (e) { return Promise.reject(e); }
        return new Promise(function (res, rej) {
            var u = req.url;
            if (!/^(https?|data):/i.test(u)) { rej(new TypeError('Failed to fetch')); return; }
            if (/^data:/i.test(u)) {
                if (req.method !== 'GET') { rej(new TypeError('Failed to fetch')); return; }
            }
            var cross = !/^data:/i.test(u) && originOf(u) !== g.origin;
            if (cross && req.mode === 'same-origin') { rej(new TypeError("Failed to fetch: same-origin mode requests must be same-origin")); return; }
            var cors = cross && req.mode !== 'no-cors';
            if (req.signal && req.signal.aborted) { rej(req.signal.reason !== undefined ? req.signal.reason : new DOMException('The user aborted a request.', 'AbortError')); return; }
            var id = httpId++;
            httpPending.set(id, { res: res, rej: rej, req: req, opaque: cross && !cors });
            var body = req.__bytes ? req.__bytes.buffer.slice(req.__bytes.byteOffset, req.__bytes.byteOffset + req.__bytes.byteLength) : null;
            if (req.__bytes) def(req, '__used', true);
            try { N.http(id, u, req.method, requestHeaders(req, cross, cors), body, cors ? 1 : 0, g.origin); }
            catch (e) { httpPending.delete(id); rej(e); }
        });
    });
    def(g, '__wtHttpDone', function (id, json, bufs) {
        var p = httpPending.get(id);
        if (!p) return;
        httpPending.delete(id);
        var a = JSON.parse(json);
        if (!a.status) { p.rej(new TypeError('Failed to fetch')); return; }
        var r = Object.create(Response.prototype);
        var h = parseHead(bufs[0]);
        if (p.opaque) {
            def(r, 'status', 0); def(r, 'statusText', ''); def(r, 'type', 'opaque'); def(r, 'url', '');
            def(r, 'redirected', false); def(r, 'headers', new Headers()); def(r, '__bytes', null);
        } else {
            var nullBody = p.req.method === 'HEAD' || a.status === 204 || a.status === 205 || a.status === 304;
            def(r, 'status', a.status); def(r, 'statusText', h.text);
            def(r, 'type', /^data:/i.test(p.req.url) ? 'basic' : originOf(a.url || p.req.url) === g.origin ? 'basic' : 'cors');
            def(r, 'url', String(a.url || p.req.url).replace(/#.*$/, ''));
            def(r, 'redirected', !!a.url && a.url.replace(/#.*$/, '') !== p.req.url);
            /* (what script sees of a response: Set-Cookie never; across origins only the CORS-safelisted ones and those
             * Access-Control-Expose-Headers names) */
            var shown = new Headers();
            var expose = (h.headers.get('access-control-expose-headers') || '').toLowerCase().split(',').map(function (s) { return s.trim(); });
            var cross = r.type === 'cors';
            h.headers.__h.forEach(function (q) {
                var l = q[0].toLowerCase();
                if (l === 'set-cookie' || l === 'set-cookie2') return;
                if (cross && !/^(cache-control|content-language|content-length|content-type|expires|last-modified|pragma)$/.test(l) &&
                    expose.indexOf(l) < 0 && !(expose.indexOf('*') >= 0 && p.req.credentials !== 'include')) return;
                shown.__h.push(q);
            });
            def(r, 'headers', shown);
            def(r, '__bytes', nullBody ? null : new Uint8Array(bufs[1]));
        }
        def(r.headers, '__guard', 'immutable');
        p.res(r);
    });
    /* ---- Blob and FormData (bytes held whole; a Blob's stream() is one chunk) ---- */
    var copyBytes = function (p) {
        if (p instanceof ArrayBuffer) return new Uint8Array(p.slice(0));
        return new Uint8Array(p.buffer.slice(p.byteOffset, p.byteOffset + p.byteLength));
    };
    var oneChunkStream = function (bytes) {
        var taken = false, locked = false;
        var reader = function () {
            return {
                read: function () { if (taken) return Promise.resolve({ value: undefined, done: true }); taken = true; return Promise.resolve({ value: bytes.slice(), done: false }); },
                releaseLock: function () { locked = false; },
                cancel: function () { taken = true; return Promise.resolve(); },
                closed: Promise.resolve()
            };
        };
        var st = {
            getReader: function () { if (locked) throw new TypeError("Failed to execute 'getReader' on 'ReadableStream': ReadableStreamDefaultReader constructor can only accept readable streams that are not yet locked to a reader"); locked = true; return reader(); },
            cancel: function () { taken = true; return Promise.resolve(); },
            get locked() { return locked; }
        };
        st[Symbol.asyncIterator] = function () { var r = st.getReader(); return { next: function () { return r.read(); }, return: function () { return Promise.resolve({ value: undefined, done: true }); } }; };
        return st;
    };
    var blobOf = function (bytes, type) { var b = Object.create(Blob.prototype); def(b, '__b', bytes); def(b, '__t', type || ''); return b; };
    var mimeLower = function (t) { t = t === undefined ? '' : String(t); return /[^ -~]/.test(t) ? '' : t.toLowerCase(); };
    class Blob {
        constructor(parts, opts) {
            var chunks = [], n = 0;
            if (parts !== undefined && parts !== null) {
                if (typeof parts !== 'object' || typeof parts[Symbol.iterator] !== 'function') throw new TypeError("Failed to construct 'Blob': The provided value cannot be converted to a sequence.");
                for (var p of parts) {
                    var b = p instanceof Blob ? p.__b : p instanceof ArrayBuffer || ArrayBuffer.isView(p) ? copyBytes(p) : utf8(String(p));
                    chunks.push(b); n += b.length;
                }
            }
            var all = new Uint8Array(n), o = 0;
            chunks.forEach(function (c) { all.set(c, o); o += c.length; });
            def(this, '__b', all); def(this, '__t', mimeLower(opts && opts.type));
        }
        get size() { return this.__b.length; }
        get type() { return this.__t; }
        get __bodyBytes() { return this.__b; }
        get __bodyType() { return this.__t || null; }
        slice(start, end, type) {
            var n = this.__b.length, rel = function (x, d) { x = x === undefined ? d : Math.trunc(+x) || 0; return x < 0 ? Math.max(n + x, 0) : Math.min(x, n); };
            var s = rel(start, 0), e = rel(end, n);
            return blobOf(this.__b.slice(s, Math.max(s, e)), mimeLower(type));
        }
        arrayBuffer() { var b = this.__b; return Promise.resolve(b.buffer.slice(b.byteOffset, b.byteOffset + b.byteLength)); }
        bytes() { return Promise.resolve(this.__b.slice()); }
        text() { return Promise.resolve(unutf8(this.__b)); }
        stream() { return oneChunkStream(this.__b); }
        get [Symbol.toStringTag]() { return 'Blob'; }
    }
    def(g, 'Blob', Blob);
    var formEntry = function (n, v, fn) {
        n = String(n);
        if (v instanceof Blob) { var f = blobOf(v.__b, v.__t); def(f, 'name', fn !== undefined ? String(fn) : v.name !== undefined ? v.name : 'blob'); return [n, f]; }
        return [n, String(v)];
    };
    class FormData {
        constructor(form) {
            if (form !== undefined) throw new TypeError("Failed to construct 'FormData': parameter 1 is not of type 'HTMLFormElement'.");
            def(this, '__e', []);
        }
        append(n, v, fn) { this.__e.push(formEntry(n, v, fn)); }
        set(n, v, fn) {
            var e = formEntry(n, v, fn), i = this.__e.findIndex(function (x) { return x[0] === e[0]; });
            if (i < 0) { this.__e.push(e); return; }
            this.__e[i] = e;
            for (var k = this.__e.length - 1; k > i; k--) if (this.__e[k][0] === e[0]) this.__e.splice(k, 1);
        }
        get(n) { n = String(n); var e = this.__e.find(function (x) { return x[0] === n; }); return e ? e[1] : null; }
        getAll(n) { n = String(n); return this.__e.filter(function (x) { return x[0] === n; }).map(function (x) { return x[1]; }); }
        has(n) { n = String(n); return this.__e.some(function (x) { return x[0] === n; }); }
        delete(n) { n = String(n); def(this, '__e', this.__e.filter(function (x) { return x[0] !== n; })); }
        forEach(cb, thisArg) { this.__e.slice().forEach(function (x) { cb.call(thisArg, x[1], x[0], this); }, this); }
        entries() { return this.__e.map(function (x) { return [x[0], x[1]]; })[Symbol.iterator](); }
        keys() { return this.__e.map(function (x) { return x[0]; })[Symbol.iterator](); }
        values() { return this.__e.map(function (x) { return x[1]; })[Symbol.iterator](); }
        [Symbol.iterator]() { return this.entries(); }
        get __bodyType() { this.__multipart(); return 'multipart/form-data; boundary=' + this.__bd; }
        get __bodyBytes() { return this.__multipart(); }
        __multipart() {
            if (!this.__bd) { var r = new Uint8Array(16); N.random(r); def(this, '__bd', '----CyberFormBoundary' + Array.prototype.map.call(r, function (x) { return 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789'[x % 62]; }).join('')); }
            var parts = [], bd = this.__bd;
            var esc = function (s) { return s.replace(/\n/g, '%0A').replace(/\r/g, '%0D').replace(/"/g, '%22'); };
            this.__e.forEach(function (x) {
                var head = '--' + bd + '\r\nContent-Disposition: form-data; name="' + esc(x[0]) + '"';
                if (x[1] instanceof Blob) {
                    parts.push(utf8(head + '; filename="' + esc(x[1].name) + '"\r\nContent-Type: ' + (x[1].type || 'application/octet-stream') + '\r\n\r\n'));
                    parts.push(x[1].__b); parts.push(utf8('\r\n'));
                } else parts.push(utf8(head + '\r\n\r\n' + x[1].replace(/\r\n|\r|\n/g, '\r\n') + '\r\n'));
            });
            parts.push(utf8('--' + bd + '--\r\n'));
            var n = 0; parts.forEach(function (p) { n += p.length; });
            var out = new Uint8Array(n), o = 0;
            parts.forEach(function (p) { out.set(p, o); o += p.length; });
            return out;
        }
        get [Symbol.toStringTag]() { return 'FormData'; }
    }
    def(g, 'FormData', FormData);

    /* ---- XMLHttpRequest (fetch's network path; a synchronous one through __wtHttp's waiting form) ---- */
    class ProgressEvent extends Event {
        constructor(type, init) { super(type, init); init = init || {}; this.lengthComputable = !!init.lengthComputable; this.loaded = +init.loaded || 0; this.total = +init.total || 0; }
    }
    def(g, 'ProgressEvent', ProgressEvent);
    class XMLHttpRequestEventTarget extends EventTarget { }
    ['loadstart', 'progress', 'abort', 'error', 'load', 'timeout', 'loadend'].forEach(function (t) { def(XMLHttpRequestEventTarget.prototype, 'on' + t, null); });
    class XMLHttpRequest extends XMLHttpRequestEventTarget {
        constructor() {
            super();
            def(this, '__s', { rs: 0, method: 'GET', url: '', hs: [], status: 0, text: '', rh: null, rt: '', wc: false, timeout: 0, sending: false, gen: 0, body: null, rurl: '', sync: false, mime: null });
            def(this, 'upload', new XMLHttpRequestEventTarget());
        }
        get readyState() { return this.__s.rs; }
        get status() { return this.__s.status; }
        get statusText() { return this.__s.text; }
        get responseURL() { return this.__s.rurl; }
        get responseType() { return this.__s.rt; }
        set responseType(v) {
            v = String(v);
            if (['', 'arraybuffer', 'blob', 'document', 'json', 'text'].indexOf(v) < 0) return;
            if (this.__s.rs >= 3) throw new DOMException("Failed to set the 'responseType' property on 'XMLHttpRequest': The response type cannot be set if the object's state is LOADING or DONE.", 'InvalidStateError');
            this.__s.rt = v;
        }
        get withCredentials() { return this.__s.wc; }
        set withCredentials(v) {
            if (this.__s.rs > 1 || this.__s.sending) throw new DOMException("Failed to set the 'withCredentials' property on 'XMLHttpRequest': The value may only be set if the object's state is UNSENT or OPENED.", 'InvalidStateError');
            this.__s.wc = !!v;
        }
        get timeout() { return this.__s.timeout; }
        set timeout(v) { this.__s.timeout = Math.max(0, +v >>> 0); }
        open(method, u, async) {
            var s = this.__s;
            method = String(method);
            if (!/^[!#$%&'*+\-.^_`|~0-9A-Za-z]+$/.test(method)) throw new DOMException("Failed to execute 'open' on 'XMLHttpRequest': '" + method + "' is not a valid HTTP method.", 'SyntaxError');
            if (/^(connect|trace|track)$/i.test(method)) throw new DOMException("Failed to execute 'open' on 'XMLHttpRequest': '" + method + "' HTTP method is unsupported.", 'SecurityError');
            if (/^(delete|get|head|options|post|put)$/i.test(method)) method = method.toUpperCase();
            var abs;
            try { abs = resolve(u, baseUrl); } catch (e) { throw new DOMException("Failed to execute 'open' on 'XMLHttpRequest': Invalid URL", 'SyntaxError'); }
            s.gen++;
            s.method = method; s.url = abs; s.hs = []; s.sync = arguments.length > 2 && !async;
            s.status = 0; s.text = ''; s.rh = null; s.body = null; s.rurl = ''; s.sending = false;
            if (s.rs !== 1) { s.rs = 1; this.__fire('readystatechange'); }
        }
        setRequestHeader(n, v) {
            var s = this.__s;
            if (s.rs !== 1 || s.sending) throw new DOMException("Failed to execute 'setRequestHeader' on 'XMLHttpRequest': The object's state must be OPENED.", 'InvalidStateError');
            n = String(n);
            if (!/^[!#$%&'*+\-.^_`|~0-9A-Za-z]+$/.test(n)) throw new DOMException("Failed to execute 'setRequestHeader' on 'XMLHttpRequest': '" + n + "' is not a valid HTTP header field name.", 'SyntaxError');
            var l = n.toLowerCase();
            for (var i = 0; i < s.hs.length; i++) if (s.hs[i][0].toLowerCase() === l) { s.hs[i][1] += ', ' + normValue(v); return; }
            s.hs.push([n, normValue(v)]);
        }
        overrideMimeType(m) { this.__s.mime = String(m); }
        getResponseHeader(n) {
            var s = this.__s;
            if (s.rs < 2 || !s.rh) return null;
            return s.rh.get(String(n));
        }
        getAllResponseHeaders() {
            var s = this.__s;
            if (s.rs < 2 || !s.rh) return '';
            var out = [];
            s.rh.__h.forEach(function (p) { out.push([p[0].toLowerCase(), p[1]]); });
            out.sort(function (a, b) { return a[0] < b[0] ? -1 : a[0] > b[0] ? 1 : 0; });
            return out.map(function (p) { return p[0] + ': ' + p[1] + '\r\n'; }).join('');
        }
        get responseText() {
            var s = this.__s;
            if (s.rt !== '' && s.rt !== 'text') throw new DOMException("Failed to read the 'responseText' property from 'XMLHttpRequest': The value is only accessible if the object's 'responseType' is '' or 'text' (was '" + s.rt + "').", 'InvalidStateError');
            if (s.rs < 3 || !s.body) return '';
            if (s.textCache === undefined) {
                /* (the text's encoding: overrideMimeType's charset, else the response's; x-user-defined maps bytes
                 * 0x80-0xFF to U+F780-U+F7FF, binary read as text, Encoding 14.5) */
                var cs = /;\s*charset=["']?([^;"'\s]+)/i.exec(s.mime || (s.rh && s.rh.get('content-type')) || '');
                cs = cs ? cs[1].toLowerCase() : 'utf-8';
                if (cs === 'x-user-defined') {
                    var parts = [], b = s.body;
                    for (var i = 0; i < b.length; i += 8192) {
                        var u = new Uint16Array(Math.min(8192, b.length - i));
                        for (var k = 0; k < u.length; k++) { var x = b[i + k]; u[k] = x < 0x80 ? x : 0xF700 + x; }
                        parts.push(String.fromCharCode.apply(null, u));
                    }
                    s.textCache = parts.join('');
                } else if (/^(iso-8859-1|latin1|us-ascii|ascii|windows-1252|l1)$/.test(cs)) s.textCache = new TextDecoder('windows-1252').decode(s.body);
                else if (/^utf-16(le)?$/.test(cs)) s.textCache = new TextDecoder('utf-16le').decode(s.body);
                else s.textCache = unutf8(s.body);
            }
            return s.textCache;
        }
        get response() {
            var s = this.__s;
            if (s.rt === '' || s.rt === 'text') return this.responseText;
            if (s.rs !== 4 || !s.body) return null;
            if (s.made !== undefined) return s.made;
            var b = s.body;
            if (s.rt === 'arraybuffer') s.made = b.buffer.slice(b.byteOffset, b.byteOffset + b.byteLength);
            else if (s.rt === 'blob') s.made = blobOf(b.slice(), mimeLower(s.mime || (s.rh && s.rh.get('content-type')) || ''));
            else if (s.rt === 'json') { try { s.made = JSON.parse(unutf8(b)); } catch (e) { s.made = null; } }
            else s.made = null;
            return s.made;
        }
        get responseXML() { return null; }
        __fire(type, prog) {
            this.dispatchEvent(type === 'readystatechange' ? new Event(type) : new ProgressEvent(type, prog || {}));
        }
        __done(gen, r, bytes) {
            var s = this.__s;
            if (gen !== s.gen) return;
            s.sending = false;
            s.status = r.status; s.text = r.statusText; s.rh = r.headers; s.rurl = r.url;
            s.body = bytes; s.made = undefined; s.textCache = undefined;
            var n = bytes ? bytes.length : 0, p = { lengthComputable: true, loaded: n, total: n };
            if (!s.sync) {
                s.rs = 2; this.__fire('readystatechange'); if (gen !== s.gen) return;
                s.rs = 3; this.__fire('readystatechange'); if (gen !== s.gen) return;
                this.__fire('progress', p); if (gen !== s.gen) return;
            }
            s.rs = 4; this.__fire('readystatechange');
            if (gen !== s.gen) return;
            this.__fire('load', p); this.__fire('loadend', p);
        }
        __fail(gen, kind) {
            var s = this.__s;
            if (gen !== s.gen) return;
            s.sending = false; s.status = 0; s.text = ''; s.rh = null; s.body = null; s.rs = 4;
            if (s.sync) throw new DOMException("Failed to execute 'send' on 'XMLHttpRequest': Failed to load '" + s.url + "'.", 'NetworkError');
            this.__fire('readystatechange');
            if (gen !== s.gen) return;
            this.__fire(kind); this.__fire('loadend');
        }
        send(body) {
            var s = this.__s, self = this;
            if (s.rs !== 1 || s.sending) throw new DOMException("Failed to execute 'send' on 'XMLHttpRequest': The object's state must be OPENED.", 'InvalidStateError');
            if (s.method === 'GET' || s.method === 'HEAD') body = null;
            var init = { method: s.method, headers: s.hs, credentials: s.wc ? 'include' : 'same-origin', mode: 'cors' };
            if (body !== undefined && body !== null) init.body = body;
            var req = new Request(s.url, init);
            var gen = s.gen;
            s.sending = true;
            if (s.sync) {
                var u = req.url, cross = !/^data:/i.test(u) && originOf(u) !== g.origin, r = null;
                try { r = /^(https?|data):/i.test(u) ? N.http(-1, u, req.method, requestHeaders(req, cross, cross), req.__bytes ? copyBytes(req.__bytes).buffer : null, cross ? 1 : 0, g.origin) : null; } catch (e) { r = null; }
                if (!r || !r.status) { this.__fail(gen, 'error'); return; }
                var h = parseHead(r.head);
                this.__done(gen, { status: r.status, statusText: h.text, headers: h.headers, url: r.url || u }, new Uint8Array(r.body));
                return;
            }
            this.__fire('loadstart', { loaded: 0, total: 0 });
            if (s.timeout > 0) setTimeout(function () { if (gen === s.gen && s.sending) { s.gen++; s.sending = false; s.rs = 4; self.__fire('readystatechange'); self.__fire('timeout'); self.__fire('loadend'); } }, s.timeout);
            g.fetch(req).then(function (r) {
                if (gen !== s.gen) return;
                return r.arrayBuffer().then(function (ab) { self.__done(gen, r, new Uint8Array(ab)); });
            }).catch(function () { self.__fail(gen, 'error'); });
        }
        abort() {
            var s = this.__s, was = s.sending;
            s.gen++;
            if (was) { s.sending = false; s.rs = 4; s.status = 0; this.__fire('readystatechange'); this.__fire('abort'); this.__fire('loadend'); }
            if (s.rs === 4) s.rs = 0;
        }
        get [Symbol.toStringTag]() { return 'XMLHttpRequest'; }
    }
    def(XMLHttpRequest.prototype, 'onreadystatechange', null);
    [['UNSENT', 0], ['OPENED', 1], ['HEADERS_RECEIVED', 2], ['LOADING', 3], ['DONE', 4]].forEach(function (p) {
        Object.defineProperty(XMLHttpRequest, p[0], { value: p[1], enumerable: true });
        Object.defineProperty(XMLHttpRequest.prototype, p[0], { value: p[1], enumerable: true });
    });
    def(g, 'XMLHttpRequestEventTarget', XMLHttpRequestEventTarget);
    def(g, 'XMLHttpRequest', XMLHttpRequest);

    /* ---- MessageChannel (both ports in this worker: a port given to another thread cannot be cloned) ---- */
    var illegal = function () { throw new TypeError('Illegal constructor'); };
    class MessagePort extends EventTarget {
        constructor() { super(); illegal(); }
        postMessage(m, tr) {
            if (this.__closed) return;
            var list = Array.isArray(tr) ? tr : tr && typeof tr === 'object' && Array.isArray(tr.transfer) ? tr.transfer : [];
            var bufs = [], w = wire(m, new Map(), bufs);
            var data = unwire(JSON.parse(JSON.stringify(w)), [], bufs.map(function (b) { return list.indexOf(b) >= 0 ? b : b.slice(0); }));
            var o = this.__other;
            if (!o || o.__closed) return;
            o.__q.push(data);
            o.__pump();
        }
        start() { if (!this.__started) { this.__started = true; this.__pump(); } }
        close() { this.__closed = true; this.__q.length = 0; }
        __pump() {
            if (!this.__started || this.__busy || !this.__q.length) return;
            var self = this;
            this.__busy = true;
            addTimer(function () {
                self.__busy = false;
                if (self.__closed || !self.__q.length) return;
                var d = self.__q.shift();
                self.dispatchEvent(new MessageEvent('message', { data: d }));
                self.__pump();
            }, 0, [], false);
        }
        get onmessage() { return this.__om || null; }
        set onmessage(f) { this.__om = typeof f === 'function' ? f : null; this.start(); }
        get [Symbol.toStringTag]() { return 'MessagePort'; }
    }
    def(MessagePort.prototype, 'onmessageerror', null);
    var makePort = function () {
        var p = Object.create(MessagePort.prototype);
        def(p, '__l', Object.create(null)); def(p, '__q', []);
        p.__started = false; p.__busy = false; p.__closed = false; p.__om = null;
        return p;
    };
    class MessageChannel {
        constructor() {
            var a = makePort(), b = makePort();
            def(a, '__other', b); def(b, '__other', a);
            def(this, 'port1', a); def(this, 'port2', b);
        }
    }
    def(g, 'MessagePort', MessagePort);
    def(g, 'MessageChannel', MessageChannel);

    /* ---- ImageData, ImageBitmap, OffscreenCanvas: a 2D context drawn on the CPU (images copied, rects
     * filled and cleared; text and paths keep a worker on the page's thread, worker_thread.c) ---- */
    class ImageData {
        constructor(a, b, c) {
            var data, w, h;
            if (a instanceof Uint8ClampedArray) {
                data = a; w = b >>> 0;
                if (!data.length || data.length % 4) throw new DOMException("Failed to construct 'ImageData': The input data length is not a multiple of 4.", 'InvalidStateError');
                if (!w || (data.length / 4) % w) throw new DOMException("Failed to construct 'ImageData': The input data length is not a multiple of (4 * width).", 'IndexSizeError');
                h = data.length / 4 / w;
                if (c !== undefined && (c >>> 0) !== h) throw new DOMException("Failed to construct 'ImageData': The input data length is not equal to (4 * width * height).", 'IndexSizeError');
            } else {
                w = a >>> 0; h = b >>> 0;
                if (!w) throw new DOMException("Failed to construct 'ImageData': The source width is zero or not a number.", 'IndexSizeError');
                if (!h) throw new DOMException("Failed to construct 'ImageData': The source height is zero or not a number.", 'IndexSizeError');
                data = new Uint8ClampedArray(w * h * 4);
            }
            def(this, '__d', data); def(this, '__w', w); def(this, '__h', h);
        }
        get width() { return this.__w; }
        get height() { return this.__h; }
        get data() { return this.__d; }
        get colorSpace() { return 'srgb'; }
        get [Symbol.toStringTag]() { return 'ImageData'; }
    }
    def(g, 'ImageData', ImageData);
    class ImageBitmap {
        constructor() { illegal(); }
        get width() { return this.__px ? this.__w : 0; }
        get height() { return this.__px ? this.__h : 0; }
        close() { def(this, '__px', null); }
        get [Symbol.toStringTag]() { return 'ImageBitmap'; }
    }
    def(g, 'ImageBitmap', ImageBitmap);
    /* (a bitmap's pixels: straight RGBA, width * height * 4) */
    var bitmapOf = function (px, w, h) { var b = Object.create(ImageBitmap.prototype); def(b, '__px', px); def(b, '__w', w); def(b, '__h', h); return b; };
    /* (an image source's pixels (straight RGBA: bitmaps', ImageData's and this canvas's alike) and size) */
    var sourcePixels = function (im, what) {
        if (im instanceof ImageBitmap) { if (!im.__px) throw new DOMException("Failed to execute '" + what + "': The image source is detached.", 'InvalidStateError'); return { px: im.__px, w: im.__w, h: im.__h }; }
        if (im instanceof OffscreenCanvas) return { px: im.__pixels(), w: im.__w, h: im.__h };
        if (im instanceof ImageData) return { px: im.__d, w: im.__w, h: im.__h };
        throw new TypeError("Failed to execute '" + what + "': The provided value is not of type '(ImageBitmap or ImageData or OffscreenCanvas)'.");
    };
    def(g, 'createImageBitmap', function createImageBitmap(src, a, b, c, d, opts) {
        var argc = arguments.length;
        return new Promise(function (res, rej) {
            if (argc === 0) { rej(new TypeError("Failed to execute 'createImageBitmap': 1 argument required, but only 0 present.")); return; }
            var crop = argc >= 5;
            if (!crop) opts = a;
            if (crop && (!(c | 0) || !(d | 0))) { rej(new RangeError("Failed to execute 'createImageBitmap': The crop rect " + (!(c | 0) ? 'width' : 'height') + ' is 0.')); return; }
            opts = opts && typeof opts === 'object' ? opts : {};
            var finish = function (s) {
                var px = s.px, w = s.w, h = s.h;
                var sx = 0, sy = 0, sw = w, sh = h;
                if (crop) { sx = a | 0; sy = b | 0; sw = c | 0; sh = d | 0; if (sw < 0) { sx += sw; sw = -sw; } if (sh < 0) { sy += sh; sh = -sh; } }
                var rw = opts.resizeWidth !== undefined ? opts.resizeWidth >>> 0 : -1, rh = opts.resizeHeight !== undefined ? opts.resizeHeight >>> 0 : -1;
                var ow = rw >= 0 ? rw : rh >= 0 ? Math.max(1, Math.round(sw * rh / sh)) : sw;
                var oh = rh >= 0 ? rh : rw >= 0 ? Math.max(1, Math.round(sh * rw / sw)) : sh;
                if (!ow || !oh) throw new DOMException("Failed to execute 'createImageBitmap': The resize width or height is 0.", 'InvalidStateError');
                var flip = opts.imageOrientation === 'flipY';
                var out = new Uint8ClampedArray(ow * oh * 4), s32 = new Uint32Array(px.buffer, px.byteOffset, px.length >> 2), o32 = new Uint32Array(out.buffer);
                for (var y = 0; y < oh; y++) {
                    var yy = sy + Math.floor((y + 0.5) * sh / oh);
                    if (yy < 0 || yy >= h) continue;
                    var orow = (flip ? oh - 1 - y : y) * ow;
                    if (ow === sw && sx >= 0 && sx + sw <= w) { o32.set(s32.subarray(yy * w + sx, yy * w + sx + sw), orow); continue; }
                    for (var x = 0; x < ow; x++) {
                        var xx = sx + Math.floor((x + 0.5) * sw / ow);
                        if (xx >= 0 && xx < w) o32[orow + x] = s32[yy * w + xx];
                    }
                }
                return bitmapOf(out, ow, oh);
            };
            try {
                if (src instanceof Blob) {
                    var r = N.decode(src.__b.buffer.slice(src.__b.byteOffset, src.__b.byteOffset + src.__b.byteLength));
                    if (!r) { rej(new DOMException("Failed to execute 'createImageBitmap': The source image could not be decoded.", 'InvalidStateError')); return; }
                    res(finish({ px: new Uint8ClampedArray(r[2]), w: r[0], h: r[1] }));
                    return;
                }
                res(finish(sourcePixels(src, 'createImageBitmap')));
            } catch (e) { rej(e); }
        });
    });
    var NAMED = { black: [0, 0, 0], white: [255, 255, 255], red: [255, 0, 0], green: [0, 128, 0], blue: [0, 0, 255], yellow: [255, 255, 0], gray: [128, 128, 128], grey: [128, 128, 128], lime: [0, 255, 0], cyan: [0, 255, 255], aqua: [0, 255, 255], magenta: [255, 0, 255], fuchsia: [255, 0, 255], silver: [192, 192, 192], maroon: [128, 0, 0], navy: [0, 0, 128], olive: [128, 128, 0], purple: [128, 0, 128], teal: [0, 128, 128], orange: [255, 165, 0] };
    /* (a CSS color as [r, g, b, a] 0-255 straight; null when not one this context knows) */
    var parseColor = function (v) {
        var s = String(v).trim().toLowerCase(), m;
        if (s === 'transparent') return [0, 0, 0, 0];
        if (NAMED[s]) return NAMED[s].concat(255);
        if ((m = /^#([0-9a-f]{3,8})$/.exec(s))) {
            var h = m[1];
            if (h.length === 3 || h.length === 4) h = h.split('').map(function (x) { return x + x; }).join('');
            if (h.length !== 6 && h.length !== 8) return null;
            return [parseInt(h.slice(0, 2), 16), parseInt(h.slice(2, 4), 16), parseInt(h.slice(4, 6), 16), h.length === 8 ? parseInt(h.slice(6, 8), 16) : 255];
        }
        if ((m = /^rgba?\(\s*([^)]*)\)$/.exec(s))) {
            var p = m[1].split(/\s*[,/]\s*|\s+/).filter(Boolean);
            if (p.length < 3) return null;
            var ch = function (x) { return /%$/.test(x) ? Math.round(parseFloat(x) * 2.55) : Math.round(parseFloat(x)); };
            var al = p.length > 3 ? (/%$/.test(p[3]) ? parseFloat(p[3]) / 100 : parseFloat(p[3])) : 1;
            var r = [ch(p[0]), ch(p[1]), ch(p[2]), Math.round(Math.max(0, Math.min(1, al)) * 255)];
            return r.some(function (x) { return x !== x; }) ? null : r.map(function (x) { return Math.max(0, Math.min(255, x)); });
        }
        return null;
    };
    var notHere = function (what) { return function () { throw new DOMException("Failed to execute '" + what + "' on 'OffscreenCanvasRenderingContext2D': not available in this worker.", 'NotSupportedError'); }; };
    class OffscreenCanvasRenderingContext2D {
        constructor() { illegal(); }
        get canvas() { return this.__cv; }
        get globalAlpha() { return this.__st.alpha; }
        set globalAlpha(v) { v = +v; if (v >= 0 && v <= 1) this.__st.alpha = v; }
        get globalCompositeOperation() { return this.__st.op; }
        set globalCompositeOperation(v) { v = String(v); if (v === 'source-over' || v === 'copy' || v === 'destination-out') this.__st.op = v; }
        get fillStyle() { return this.__st.fillText; }
        set fillStyle(v) { var c = typeof v === 'string' ? parseColor(v) : null; if (c) { this.__st.fill = c; this.__st.fillText = String(v); } }
        get strokeStyle() { return this.__st.strokeText; }
        set strokeStyle(v) { if (typeof v === 'string' && parseColor(v)) this.__st.strokeText = String(v); }
        get imageSmoothingEnabled() { return this.__st.smooth; }
        set imageSmoothingEnabled(v) { this.__st.smooth = !!v; }
        get imageSmoothingQuality() { return this.__st.quality; }
        set imageSmoothingQuality(v) { if (['low', 'medium', 'high'].indexOf(String(v)) >= 0) this.__st.quality = String(v); }
        save() { var s = this.__st; this.__stack.push({ alpha: s.alpha, op: s.op, fill: s.fill, fillText: s.fillText, strokeText: s.strokeText, smooth: s.smooth, quality: s.quality, m: s.m.slice() }); }
        restore() { var s = this.__stack.pop(); if (s) def(this, '__st', s); }
        reset() { this.__cv.__clear(); this.__init(); }
        __init() {
            def(this, '__st', { alpha: 1, op: 'source-over', fill: [0, 0, 0, 255], fillText: '#000000', strokeText: '#000000', smooth: true, quality: 'low', m: [1, 0, 0, 1, 0, 0] });
            def(this, '__stack', []);
        }
        setTransform(a, b, c, d, e, f) {
            if (a && typeof a === 'object') { var o = a; a = o.a !== undefined ? o.a : o.m11 !== undefined ? o.m11 : 1; b = o.b || o.m12 || 0; c = o.c || o.m21 || 0; d = o.d !== undefined ? o.d : o.m22 !== undefined ? o.m22 : 1; e = o.e || o.m41 || 0; f = o.f || o.m42 || 0; }
            else if (a === undefined) { a = 1; b = 0; c = 0; d = 1; e = 0; f = 0; }
            var m = [+a, +b, +c, +d, +e, +f];
            if (m.every(isFinite)) this.__st.m = m;
        }
        resetTransform() { this.__st.m = [1, 0, 0, 1, 0, 0]; }
        getTransform() { var m = this.__st.m; return { a: m[0], b: m[1], c: m[2], d: m[3], e: m[4], f: m[5], is2D: true, isIdentity: m[0] === 1 && !m[1] && !m[2] && m[3] === 1 && !m[4] && !m[5] }; }
        transform(a, b, c, d, e, f) {
            var m = this.__st.m, n = [+a, +b, +c, +d, +e, +f];
            if (!n.every(isFinite)) return;
            this.__st.m = [m[0] * n[0] + m[2] * n[1], m[1] * n[0] + m[3] * n[1], m[0] * n[2] + m[2] * n[3], m[1] * n[2] + m[3] * n[3], m[0] * n[4] + m[2] * n[5] + m[4], m[1] * n[4] + m[3] * n[5] + m[5]];
        }
        translate(x, y) { this.transform(1, 0, 0, 1, x, y); }
        scale(x, y) { this.transform(x, 0, 0, y, 0, 0); }
        rotate(r) { r = +r; this.transform(Math.cos(r), Math.sin(r), -Math.sin(r), Math.cos(r), 0, 0); }
        /* (a user-space rect in device pixels [x0, y0, x1, y1]; only axis-aligned transforms here) */
        __rect(x, y, w, h) {
            var m = this.__st.m;
            if (m[1] || m[2]) throw new DOMException('Rotated or skewed drawing is not available in this worker.', 'NotSupportedError');
            var ax = m[0] * x + m[4], ay = m[3] * y + m[5], bx = m[0] * (x + w) + m[4], by = m[3] * (y + h) + m[5];
            return [Math.min(ax, bx), Math.min(ay, by), Math.max(ax, bx), Math.max(ay, by)];
        }
        __clip(r) {
            var W = this.__cv.__w, H = this.__cv.__h;
            return [Math.max(0, Math.round(r[0])), Math.max(0, Math.round(r[1])), Math.min(W, Math.round(r[2])), Math.min(H, Math.round(r[3]))];
        }
        clearRect(x, y, w, h) {
            if (![x, y, w, h].every(isFinite)) return;
            var c = this.__clip(this.__rect(+x, +y, +w, +h)), px = this.__cv.__pixels(), W = this.__cv.__w;
            for (var yy = c[1]; yy < c[3]; yy++) px.fill(0, (yy * W + c[0]) * 4, (yy * W + c[2]) * 4);
        }
        fillRect(x, y, w, h) {
            if (![x, y, w, h].every(isFinite)) return;
            var s = this.__st, c = this.__clip(this.__rect(+x, +y, +w, +h)), px = this.__cv.__pixels(), W = this.__cv.__w;
            var a = s.fill[3] * s.alpha / 255;
            for (var yy = c[1]; yy < c[3]; yy++)
                for (var i = (yy * W + c[0]) * 4, e = (yy * W + c[2]) * 4; i < e; i += 4) this.__put(px, i, s.fill[0], s.fill[1], s.fill[2], 255 * a);
        }
        /* (one source pixel, straight color and alpha 0-255, onto px (straight) at byte i, by the composite operation) */
        __put(px, i, r, g_, b, a) {
            var op = this.__st.op;
            if (op === 'copy') { px[i] = r; px[i + 1] = g_; px[i + 2] = b; px[i + 3] = a; return; }
            if (op === 'destination-out') { px[i + 3] = px[i + 3] * (1 - a / 255); if (!px[i + 3]) px[i] = px[i + 1] = px[i + 2] = 0; return; }
            var da = px[i + 3];
            if (a >= 255 || !da) { px[i] = r; px[i + 1] = g_; px[i + 2] = b; px[i + 3] = a; return; }
            if (!a) return;
            var sa = a / 255, dk = da / 255 * (1 - sa), oa = sa + dk;
            px[i] = (r * sa + px[i] * dk) / oa; px[i + 1] = (g_ * sa + px[i + 1] * dk) / oa; px[i + 2] = (b * sa + px[i + 2] * dk) / oa; px[i + 3] = oa * 255;
        }
        drawImage(im) {
            var n = arguments.length, s = sourcePixels(im, 'drawImage');
            var sx = 0, sy = 0, sw = s.w, sh = s.h, dx, dy, dw, dh;
            if (n === 3) { dx = +arguments[1]; dy = +arguments[2]; dw = sw; dh = sh; }
            else if (n === 5) { dx = +arguments[1]; dy = +arguments[2]; dw = +arguments[3]; dh = +arguments[4]; }
            else if (n === 9) { sx = +arguments[1]; sy = +arguments[2]; sw = +arguments[3]; sh = +arguments[4]; dx = +arguments[5]; dy = +arguments[6]; dw = +arguments[7]; dh = +arguments[8]; }
            else throw new TypeError("Failed to execute 'drawImage' on 'OffscreenCanvasRenderingContext2D': Valid arities are: [3, 5, 9], but " + n + ' arguments provided.');
            if (![sx, sy, sw, sh, dx, dy, dw, dh].every(isFinite) || !sw || !sh || !dw || !dh || !s.w || !s.h) return;
            if (sw < 0) { sx += sw; sw = -sw; } if (sh < 0) { sy += sh; sh = -sh; }
            if (dw < 0) { dx += dw; dw = -dw; } if (dh < 0) { dy += dh; dh = -dh; }
            var r = this.__rect(dx, dy, dw, dh), c = this.__clip(r);
            var px = this.__cv.__pixels(), W = this.__cv.__w, src = s.px, alpha = this.__st.alpha, op = this.__st.op;
            var fx = sw / (r[2] - r[0]), fy = sh / (r[3] - r[1]);
            var flipX = this.__st.m[0] < 0, flipY = this.__st.m[3] < 0;
            var d32 = new Uint32Array(px.buffer), s32 = new Uint32Array(src.buffer, src.byteOffset, src.length >> 2);
            var sx0 = Math.floor(sx), sy0 = Math.floor(sy), sx1 = Math.min(s.w, Math.ceil(sx + sw)), sy1 = Math.min(s.h, Math.ceil(sy + sh));
            for (var y = c[1]; y < c[3]; y++) {
                var ty = flipY ? r[3] - (y + 0.5) : y + 0.5 - r[1];
                var yy = Math.floor(sy + ty * fy);
                if (yy < sy0 || yy >= sy1 || yy < 0) continue;
                for (var x = c[0]; x < c[2]; x++) {
                    var tx = flipX ? r[2] - (x + 0.5) : x + 0.5 - r[0];
                    var xx = Math.floor(sx + tx * fx);
                    if (xx < sx0 || xx >= sx1 || xx < 0) continue;
                    var k = yy * s.w + xx, si = k * 4, a = src[si + 3];
                    if (a === 255 && alpha === 1 && op !== 'destination-out') { d32[y * W + x] = s32[k]; continue; }
                    if (a === 0 && op !== 'copy') continue;
                    this.__put(px, (y * W + x) * 4, src[si], src[si + 1], src[si + 2], a * alpha);
                }
            }
        }
        createImageData(w, h) {
            if (w instanceof ImageData) return new ImageData(w.width, w.height);
            return new ImageData(Math.abs(w | 0), Math.abs(h | 0));
        }
        getImageData(sx, sy, sw, sh) {
            sx = Math.floor(+sx) || 0; sy = Math.floor(+sy) || 0; sw = Math.trunc(+sw) || 0; sh = Math.trunc(+sh) || 0;
            if (!sw || !sh) throw new DOMException("Failed to execute 'getImageData' on 'OffscreenCanvasRenderingContext2D': The source " + (!sw ? 'width' : 'height') + ' is 0.', 'IndexSizeError');
            if (sw < 0) { sx += sw; sw = -sw; } if (sh < 0) { sy += sh; sh = -sh; }
            var out = new ImageData(sw, sh), od = out.data, px = this.__cv.__pixels(), W = this.__cv.__w, H = this.__cv.__h;
            for (var y = 0; y < sh; y++) {
                var yy = sy + y;
                if (yy < 0 || yy >= H) continue;
                var x0 = Math.max(0, -sx), x1 = Math.min(sw, W - sx);
                if (x1 <= x0) continue;
                od.set(px.subarray((yy * W + sx + x0) * 4, (yy * W + sx + x1) * 4), (y * sw + x0) * 4);
            }
            return out;
        }
        putImageData(im, dx, dy, x0, y0, w0, h0) {
            if (!(im instanceof ImageData)) throw new TypeError("Failed to execute 'putImageData' on 'OffscreenCanvasRenderingContext2D': parameter 1 is not of type 'ImageData'.");
            dx = Math.trunc(+dx) || 0; dy = Math.trunc(+dy) || 0;
            var w = im.width, h = im.height;
            if (x0 === undefined) { x0 = 0; y0 = 0; w0 = w; h0 = h; }
            x0 = Math.trunc(+x0) || 0; y0 = Math.trunc(+y0) || 0; w0 = Math.trunc(+w0) || 0; h0 = Math.trunc(+h0) || 0;
            if (w0 < 0) { x0 += w0; w0 = -w0; } if (h0 < 0) { y0 += h0; h0 = -h0; }
            if (x0 < 0) { w0 += x0; x0 = 0; } if (y0 < 0) { h0 += y0; y0 = 0; }
            w0 = Math.min(w0, w - x0); h0 = Math.min(h0, h - y0);
            var px = this.__cv.__pixels(), W = this.__cv.__w, H = this.__cv.__h, d = im.data;
            for (var y = y0; y < y0 + h0; y++) {
                var ty = dy + y;
                if (ty < 0 || ty >= H) continue;
                var a0 = Math.max(x0, -dx), a1 = Math.min(x0 + w0, W - dx);
                if (a1 <= a0) continue;
                px.set(d.subarray((y * w + a0) * 4, (y * w + a1) * 4), (ty * W + dx + a0) * 4);
            }
        }
        getContextAttributes() { return { alpha: true, colorSpace: 'srgb', desynchronized: false, willReadFrequently: !!this.__wrf }; }
        isContextLost() { return false; }
        get [Symbol.toStringTag]() { return 'OffscreenCanvasRenderingContext2D'; }
    }
    ['fillText', 'strokeText', 'measureText', 'beginPath', 'closePath', 'moveTo', 'lineTo', 'rect', 'roundRect', 'arc', 'arcTo', 'ellipse', 'bezierCurveTo',
     'quadraticCurveTo', 'fill', 'stroke', 'clip', 'strokeRect', 'createLinearGradient', 'createRadialGradient', 'createConicGradient', 'createPattern',
     'isPointInPath', 'isPointInStroke', 'setLineDash'].forEach(function (k) { OffscreenCanvasRenderingContext2D.prototype[k] = notHere(k); });
    class OffscreenCanvas extends EventTarget {
        constructor(w, h) {
            super();
            if (arguments.length < 2) throw new TypeError("Failed to construct 'OffscreenCanvas': 2 arguments required, but only " + arguments.length + ' present.');
            def(this, '__w', w >>> 0); def(this, '__h', h >>> 0); def(this, '__px', null); def(this, '__ctx', null); def(this, '__kind', '');
        }
        get width() { return this.__w; }
        set width(v) { this.__w = v >>> 0; this.__resized(); }
        get height() { return this.__h; }
        set height(v) { this.__h = v >>> 0; this.__resized(); }
        __resized() { this.__px = null; if (this.__ctx) this.__ctx.__init(); }
        __clear() { this.__px = null; }
        __pixels() { return this.__px || (this.__px = new Uint8ClampedArray(this.__w * this.__h * 4)); }
        getContext(type, opts) {
            type = String(type);
            if (this.__kind && this.__kind !== type) return null;
            if (type !== '2d') return null;
            if (!this.__ctx) {
                var c = Object.create(OffscreenCanvasRenderingContext2D.prototype);
                def(c, '__cv', this); def(c, '__wrf', !!(opts && opts.willReadFrequently)); c.__init();
                this.__ctx = c; this.__kind = type;
            }
            return this.__ctx;
        }
        transferToImageBitmap() {
            if (!this.__ctx) throw new DOMException("Failed to execute 'transferToImageBitmap' on 'OffscreenCanvas': Cannot transfer an ImageBitmap from an OffscreenCanvas with no context", 'InvalidStateError');
            var b = bitmapOf(this.__pixels(), this.__w, this.__h);
            this.__px = null;
            return b;
        }
        convertToBlob() { return Promise.reject(new DOMException("Failed to execute 'convertToBlob' on 'OffscreenCanvas': not available in this worker.", 'NotSupportedError')); }
        get [Symbol.toStringTag]() { return 'OffscreenCanvas'; }
    }
    def(g, 'OffscreenCanvas', OffscreenCanvas);
    def(g, 'OffscreenCanvasRenderingContext2D', OffscreenCanvasRenderingContext2D);

    /* ---- WebAssembly: wasm.js run here the first time a script looks (worker_thread.c __wtWasm) ---- */
    Object.defineProperty(g, 'WebAssembly', { configurable: true, enumerable: false,
        get: function () { delete g.WebAssembly; N.wasm(); return g.WebAssembly; },
        set: function (v) { Object.defineProperty(g, 'WebAssembly', { value: v, writable: true, configurable: true }); } });

    def(g, 'importScripts', function importScripts() {
        var urls = [];
        for (var i = 0; i < arguments.length; i++) {
            try { urls.push(resolve(arguments[i], baseUrl)); }
            catch (e) { throw new DOMException("Failed to execute 'importScripts' on 'WorkerGlobalScope': The URL '" + String(arguments[i]) + "' is invalid.", 'SyntaxError'); }
        }
        urls.forEach(function (u) {
            var r = null;
            if (/^(https?|data):/i.test(u)) {
                var hs = ['Accept: */*'];
                if (g.origin !== 'null') hs.push('Referer: ' + (originOf(u) === g.origin && /^https?:/i.test(baseUrl) ? baseUrl.replace(/#.*$/, '') : g.origin + '/'));
                r = N.http(-1, u, 'GET', hs, null, 0, g.origin);
            }
            if (!r || !(r.status >= 200 && r.status <= 299))
                throw new DOMException("Failed to execute 'importScripts' on 'WorkerGlobalScope': The script at '" + u + "' failed to load.", 'NetworkError');
            var ct = (parseHead(r.head).headers.get('content-type') || '').toLowerCase();
            if (/^(image|video|audio)\/|^text\/csv\b/.test(ct))
                throw new DOMException("Failed to execute 'importScripts' on 'WorkerGlobalScope': Refused to execute script from '" + u + "' because its MIME type ('" + ct + "') is not executable.", 'NetworkError');
            N.eval(unutf8(new Uint8Array(r.body)), r.url || u);
        });
    });
})

