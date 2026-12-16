/*
 * fetch.js - the Fetch Standard (https://fetch.spec.whatwg.org/): Headers,
 * Request, Response, the Body mixin and fetch() itself (main fetch, scheme
 * fetch for data: and blob:, HTTP fetch with CORS preflights and their
 * cache, redirects, response tainting and filtering, referrers, fetch
 * metadata), with MIME type parsing (mimesniff) and data: URLs.  One HTTP
 * hop is the engine's: __cyberHttp (js_quickjs.c), which neither follows
 * redirects nor fails on a status.  Installed in each realm by
 * platform_api_install (browser/platform_api.c), as fn(global, window).
 */
(function (global, win) {
'use strict';

var cyberHttp = global.__cyberHttp;
var dateNow = Date.now;
try { delete global.__cyberHttp; } catch (e) { }
var SX = global.__cyberStreams;
var P = Promise, PThen = Promise.prototype.then;
function TE(m) { return new TypeError(m); }
function newPromise() {
    var r = {};
    r.promise = new P(function (res, rej) { r.resolve = res; r.reject = rej; });
    return r;
}
/* (then over a promise, or over a synchronous result { __s, ok, v }: a synchronous XMLHttpRequest's fetch runs the same
 * steps, each one's result at once) */
function syncRes(ok, v) { return { __s: 1, ok: ok, v: v }; }
function then(p, f, r) {
    if (!(p && p.__s === 1)) return PThen.call(p, f, r);
    var out;
    try {
        if (p.ok) out = f ? f(p.v) : p.v;
        else if (r) out = r(p.v);
        else return p;
    } catch (e) { return syncRes(false, e); }
    return out && out.__s === 1 ? out : syncRes(true, out);
}
function res(ctl, v) { return ctl && ctl.sync ? syncRes(true, v) : P.resolve(v); }
function isObject(x) { return (typeof x === 'object' && x !== null) || typeof x === 'function'; }

/* ---- bytes ---- */
var enc = new global.TextEncoder();
function utf8(s) { return enc.encode(s); }
function utf8Decode(b) { return new global.TextDecoder().decode(b); }
function latin1(b) {
    var s = '';
    for (var i = 0; i < b.length; i += 8192) s += String.fromCharCode.apply(null, b.subarray(i, Math.min(b.length, i + 8192)));
    return s;
}
function latin1Bytes(s) {
    var b = new Uint8Array(s.length);
    for (var i = 0; i < s.length; i++) b[i] = s.charCodeAt(i) & 0xff;
    return b;
}
function concat(chunks) {
    var n = 0, i;
    for (i = 0; i < chunks.length; i++) n += chunks[i].length;
    var out = new Uint8Array(n), at = 0;
    for (i = 0; i < chunks.length; i++) { out.set(chunks[i], at); at += chunks[i].length; }
    return out;
}

/* ---- WebIDL conversions ---- */
function byteString(v, what) {
    var s = String(v);
    if (/[^\x00-\xff]/.test(s)) throw TE((what || 'Value') + ' is not a valid ByteString');
    return s;
}
function usv(v) { return String(v).toWellFormed(); }
function idlEnum(v, values, what) {
    var s = String(v);
    if (values.indexOf(s) < 0) throw TE("The provided value '" + s + "' is not a valid enum value of type " + what + '.');
    return s;
}

/* ---- MIME types (mimesniff 4) ---- */
var TOKEN = /^[!#$%&'*+\-.^_`|~0-9A-Za-z]+$/;
var QVALUE = /^[\t\x20-\x7e\x80-\xff]*$/;
function isWS(c) { return c === ' ' || c === '\t' || c === '\n' || c === '\r'; }
function trimHttpWS(s) { return s.replace(/^[\t\n\r ]+|[\t\n\r ]+$/g, ''); }
function trimHttpTabSpace(s) { return s.replace(/^[\t ]+|[\t ]+$/g, ''); }
function parseMime(input) {
    input = trimHttpWS(input);
    var n = input.length, pos = input.indexOf('/');
    if (pos < 0) return null;
    var type = input.slice(0, pos);
    if (!type || !TOKEN.test(type)) return null;
    pos++;
    var semi = input.indexOf(';', pos);
    var sub = (semi < 0 ? input.slice(pos) : input.slice(pos, semi)).replace(/[\t\n\r ]+$/, '');
    if (!sub || !TOKEN.test(sub)) return null;
    var mt = { type: type.toLowerCase(), subtype: sub.toLowerCase(), params: new Map() };
    pos = semi < 0 ? n : semi;
    while (pos < n) {
        pos++;
        while (pos < n && isWS(input[pos])) pos++;
        var start = pos;
        while (pos < n && input[pos] !== ';' && input[pos] !== '=') pos++;
        var name = input.slice(start, pos).toLowerCase();
        if (pos < n) {
            if (input[pos] === ';') continue;
            pos++;
        }
        if (pos >= n) break;
        var value;
        if (input[pos] === '"') {
            pos++;
            value = '';
            for (;;) {
                while (pos < n && input[pos] !== '"' && input[pos] !== '\\') value += input[pos++];
                if (pos >= n) break;
                var q = input[pos++];
                if (q === '\\') {
                    if (pos >= n) { value += '\\'; break; }
                    value += input[pos++];
                } else break;
            }
            while (pos < n && input[pos] !== ';') pos++;
        } else {
            start = pos;
            while (pos < n && input[pos] !== ';') pos++;
            value = input.slice(start, pos).replace(/[\t\n\r ]+$/, '');
            if (value === '') continue;
        }
        if (name && TOKEN.test(name) && QVALUE.test(value) && !mt.params.has(name)) mt.params.set(name, value);
    }
    return mt;
}
function serializeMime(mt) {
    var s = mt.type + '/' + mt.subtype;
    mt.params.forEach(function (v, k) {
        s += ';' + k + '=';
        if (v === '' || !TOKEN.test(v)) v = '"' + v.replace(/(["\\])/g, '\\$1') + '"';
        s += v;
    });
    return s;
}
function essence(mt) { return mt.type + '/' + mt.subtype; }

/* ---- header values: get, decode and split (Fetch 2.2.2) ---- */
function collectQuoted(s, pos, extract) {
    var start = pos, value = '';
    pos++;
    for (;;) {
        while (pos < s.length && s[pos] !== '"' && s[pos] !== '\\') value += s[pos++];
        if (pos >= s.length) break;
        var q = s[pos++];
        if (q === '\\') {
            if (pos >= s.length) { value += '\\'; break; }
            value += s[pos++];
        } else break;
    }
    return { value: extract ? value : s.slice(start, pos), pos: pos };
}
function decodeSplit(value) {
    var pos = 0, values = [], temp = '';
    for (;;) {
        while (pos < value.length && value[pos] !== '"' && value[pos] !== ',') temp += value[pos++];
        if (pos < value.length && value[pos] === '"') {
            var r = collectQuoted(value, pos, false);
            temp += r.value;
            pos = r.pos;
            if (pos < value.length) continue;
        }
        values.push(trimHttpTabSpace(temp));
        temp = '';
        if (pos >= value.length) return values;
        pos++;
    }
}

/* ---- header lists ---- */
function isHeaderName(n) { return TOKEN.test(n); }
function isHeaderValue(v) { return !/[\0\r\n]/.test(v) && v === trimHttpWS(v); }
function normalizeValue(v) { return trimHttpWS(v); }
function listGet(list, name) {
    name = name.toLowerCase();
    var out = null;
    for (var i = 0; i < list.length; i++)
        if (list[i][0].toLowerCase() === name) out = out === null ? list[i][1] : out + ', ' + list[i][1];
    return out;
}
function listHas(list, name) {
    name = name.toLowerCase();
    for (var i = 0; i < list.length; i++) if (list[i][0].toLowerCase() === name) return true;
    return false;
}
function listDelete(list, name) {
    name = name.toLowerCase();
    for (var i = list.length - 1; i >= 0; i--) if (list[i][0].toLowerCase() === name) list.splice(i, 1);
}
function listAppend(list, name, value) {
    var l = name.toLowerCase();
    for (var i = 0; i < list.length; i++) if (list[i][0].toLowerCase() === l) { name = list[i][0]; break; }
    list.push([name, value]);
}
function listSet(list, name, value) {
    var l = name.toLowerCase(), first = -1;
    for (var i = 0; i < list.length; i++) {
        if (list[i][0].toLowerCase() !== l) continue;
        if (first < 0) { first = i; list[i][1] = value; }
        else { list.splice(i, 1); i--; }
    }
    if (first < 0) list.push([name, value]);
}
function listGetDecodeSplit(list, name) {
    var v = listGet(list, name);
    return v === null ? null : decodeSplit(v);
}
/* (one pass grouping the values by name, not a walk of the list for each name: Gemini iterates headers of responses
 *  by the hundred) */
function sortAndCombine(list) {
    var names = [], groups = Object.create(null), out = [], i;
    for (i = 0; i < list.length; i++) {
        var l = list[i][0].toLowerCase(), g = groups[l];
        if (!g) { groups[l] = g = []; names.push(l); }
        g.push(list[i][1]);
    }
    names.sort(function (a, b) { return a < b ? -1 : a > b ? 1 : 0; });
    for (i = 0; i < names.length; i++) {
        var vs = groups[names[i]];
        if (names[i] === 'set-cookie') for (var j = 0; j < vs.length; j++) out.push(['set-cookie', vs[j]]);
        else out.push([names[i], vs.join(', ')]);
    }
    return out;
}
/* (the pairs as an iteration step sees them: computed afresh only when the list changed since the last step) */
function pairsNow(c, list) {
    var ok = c.pairs && c.snap.length === list.length;
    for (var i = 0; ok && i < list.length; i++) ok = c.snap[i] === list[i] && c.vals[i] === list[i][1] && c.keys[i] === list[i][0];
    if (!ok) {
        c.pairs = sortAndCombine(list);
        c.snap = list.slice();
        c.vals = list.map(function (e) { return e[1]; });
        c.keys = list.map(function (e) { return e[0]; });
    }
    return c.pairs;
}
/* (extract a MIME type, Fetch 3.1.7) */
function extractMime(list) {
    var charset = null, ess = null, mimeType = null;
    var values = listGetDecodeSplit(list, 'content-type');
    if (values === null) return null;
    values.forEach(function (v) {
        var temp = parseMime(v);
        if (!temp || essence(temp) === '*/*') return;
        mimeType = temp;
        if (essence(mimeType) !== ess) {
            charset = mimeType.params.has('charset') ? mimeType.params.get('charset') : null;
            ess = essence(mimeType);
        } else if (!mimeType.params.has('charset') && charset !== null) mimeType.params.set('charset', charset);
    });
    return mimeType;
}
/* (#rule lists of tokens: Access-Control-Allow-Methods and the like; null when absent, false when not one) */
function extractTokens(list, name) {
    var v = listGet(list, name);
    if (v === null) return null;
    var out = [], parts = v.split(',');
    for (var i = 0; i < parts.length; i++) {
        var t = trimHttpTabSpace(parts[i]);
        if (t === '') continue;
        if (!TOKEN.test(t)) return false;
        out.push(t);
    }
    return out;
}

var FORBIDDEN = ['accept-charset', 'accept-encoding', 'access-control-request-headers', 'access-control-request-method',
    'connection', 'content-length', 'cookie', 'cookie2', 'date', 'dnt', 'expect', 'host', 'keep-alive', 'origin', 'referer',
    'set-cookie', 'te', 'trailer', 'transfer-encoding', 'upgrade', 'via', 'x-cyber-flags'];
function forbiddenMethod(m) { m = m.toUpperCase(); return m === 'CONNECT' || m === 'TRACE' || m === 'TRACK'; }
function forbiddenRequestHeader(name, value) {
    var n = name.toLowerCase();
    if (FORBIDDEN.indexOf(n) >= 0 || n.slice(0, 6) === 'proxy-' || n.slice(0, 4) === 'sec-') return true;
    if (n === 'x-http-method' || n === 'x-http-method-override' || n === 'x-method-override')
        return decodeSplit(value).some(forbiddenMethod);
    return false;
}
function forbiddenResponseHeader(name) { var n = name.toLowerCase(); return n === 'set-cookie' || n === 'set-cookie2'; }
function corsUnsafeByte(c) {
    return (c < 0x20 && c !== 0x09) || c === 0x7f || '"():<>?@[\\]{}'.indexOf(String.fromCharCode(c)) >= 0;
}
function hasUnsafeByte(v) { for (var i = 0; i < v.length; i++) if (corsUnsafeByte(v.charCodeAt(i))) return true; return false; }
function parseRange(value, ws) {
    var m = ws ? /^bytes[\t ]*=[\t ]*(\d*)[\t ]*-[\t ]*(\d*)[\t ]*$/.exec(value) : /^bytes=(\d*)-(\d*)$/.exec(value);
    if (!m || (m[1] === '' && m[2] === '')) return null;
    var s = m[1] === '' ? null : Number(m[1]), e = m[2] === '' ? null : Number(m[2]);
    if (s !== null && e !== null && s > e) return null;
    return [s, e];
}
function corsSafelisted(name, value) {
    if (value.length > 128) return false;
    switch (name.toLowerCase()) {
    case 'accept': return !hasUnsafeByte(value);
    case 'accept-language': case 'content-language': return /^[0-9A-Za-z *,\-.;=]*$/.test(value);
    case 'content-type': {
        if (hasUnsafeByte(value)) return false;
        var mt = parseMime(value);
        if (!mt) return false;
        var e = essence(mt);
        return e === 'application/x-www-form-urlencoded' || e === 'multipart/form-data' || e === 'text/plain';
    }
    case 'range': { var r = parseRange(value, false); return !!r && r[0] !== null; }
    }
    return false;
}
function noCorsSafelistedName(n) { n = n.toLowerCase(); return n === 'accept' || n === 'accept-language' || n === 'content-language' || n === 'content-type'; }
function noCorsSafelisted(name, value) { return noCorsSafelistedName(name) && corsSafelisted(name, value); }
function corsUnsafeNames(list) {
    var unsafe = [], potentially = [], size = 0, i;
    for (i = 0; i < list.length; i++) {
        if (!corsSafelisted(list[i][0], list[i][1])) unsafe.push(list[i][0]);
        else { potentially.push(list[i][0]); size += list[i][1].length; }
    }
    if (size > 1024) unsafe = unsafe.concat(potentially);
    var seen = {}, out = [];
    for (i = 0; i < unsafe.length; i++) { var l = unsafe[i].toLowerCase(); if (!seen[l]) { seen[l] = 1; out.push(l); } }
    return out.sort();
}
var SAFE_RESPONSE = ['cache-control', 'content-language', 'content-length', 'content-type', 'expires', 'last-modified', 'pragma'];
function safeMethod(m) { return m === 'GET' || m === 'HEAD' || m === 'POST'; }
function nullBodyStatus(s) { return s === 101 || s === 103 || s === 204 || s === 205 || s === 304; }
function redirectStatus(s) { return s === 301 || s === 302 || s === 303 || s === 307 || s === 308; }

/* ---- interfaces: WebIDL shapes ---- */
function setFnName(f, name, len) {
    Object.defineProperty(f, 'name', { value: name, configurable: true });
    Object.defineProperty(f, 'length', { value: len, configurable: true });
    return f;
}
function methods(proto, list) {
    Object.keys(list).forEach(function (k) {
        var m = list[k];
        Object.defineProperty(proto, k, { value: setFnName(m[0], k, m[1]), writable: true, enumerable: true, configurable: true });
    });
}
function getters(proto, list) {
    Object.keys(list).forEach(function (k) {
        Object.defineProperty(proto, k, { get: setFnName(list[k], 'get ' + k, 0), enumerable: true, configurable: true });
    });
}
function iface(name, C, len) {
    setFnName(C, name, len);
    Object.defineProperty(C, 'prototype', { writable: false, enumerable: false, configurable: false });
    Object.defineProperty(C.prototype, 'constructor', { value: C, writable: true, enumerable: false, configurable: true });
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
    Object.defineProperty(global, name, { value: C, writable: true, enumerable: false, configurable: true });
}

/* ================================================================ Headers */
/* (the objects' states: shared by the realms of this heap (__cyberShared), so a Request, Response or Headers made in one
 * is one in another: a frame's fetch() of its parent's Request) */
var FSH = global.__cyberShared && typeof global.__cyberShared === 'object' ? (global.__cyberShared.fetchMaps || (global.__cyberShared.fetchMaps = {})) : {};
function sharedMap(k) { return FSH[k] || (FSH[k] = new WeakMap()); }
var HS = sharedMap('HS');      /* Headers -> { list, guard } */
function hs(h) { var s = HS.get(h); if (!s) throw TE('Illegal invocation'); return s; }
function newHeaders(list, guard) {
    var h = Object.create(Headers.prototype);
    HS.set(h, { list: list, guard: guard });
    return h;
}
function removePrivilegedNoCors(st) { listDelete(st.list, 'range'); }
function headersAppend(st, name, value) {
    value = normalizeValue(value);
    if (!isHeaderName(name)) throw TE("Invalid name: '" + name + "'");
    if (!isHeaderValue(value)) throw TE("Invalid value for header '" + name + "'");
    if (st.guard === 'immutable') throw TE('Headers are immutable');
    if (st.guard === 'request' && forbiddenRequestHeader(name, value)) return;
    if (st.guard === 'request-no-cors') {
        var t = listGet(st.list, name);
        t = t === null ? value : t + ', ' + value;
        if (!noCorsSafelisted(name, t)) return;
    }
    if (st.guard === 'response' && forbiddenResponseHeader(name)) return;
    listAppend(st.list, name, value);
    if (st.guard === 'request-no-cors') removePrivilegedNoCors(st);
}
function convertHeadersInit(init) {
    /* (HeadersInit: sequence<sequence<ByteString>> or record<ByteString, ByteString>) */
    if (!isObject(init)) throw TE("Failed to construct 'Headers': The provided value is not of type '(record<ByteString, ByteString> or sequence<sequence<ByteString>>)'.");
    var out = [], it = init[Symbol.iterator];
    if (it !== undefined && it !== null) {
        if (typeof it !== 'function') throw TE('@@iterator is not callable');
        for (var pair of { [Symbol.iterator]: function () { return it.call(init); } }) {
            if (!isObject(pair)) throw TE('Header pair is not a sequence');
            var arr = Array.from(pair);
            if (arr.length !== 2) throw TE('Header pair must contain exactly two items');
            out.push([byteString(arr[0]), byteString(arr[1])]);
        }
        return out;
    }
    var keys = Reflect.ownKeys(init);
    for (var i = 0; i < keys.length; i++) {
        var d = Reflect.getOwnPropertyDescriptor(init, keys[i]);
        if (d === undefined || !d.enumerable) continue;
        if (typeof keys[i] === 'symbol') throw TE('Cannot convert a Symbol to a ByteString');
        out.push([byteString(keys[i]), byteString(init[keys[i]])]);
    }
    return out;
}
function fillHeaders(st, pairs) { pairs.forEach(function (p) { headersAppend(st, p[0], p[1]); }); }
function Headers(init) {
    if (!new.target) throw TE("Failed to construct 'Headers': Please use the 'new' operator, this DOM object constructor cannot be called as a function.");
    var st = { list: [], guard: 'none' };
    HS.set(this, st);
    if (init !== undefined) fillHeaders(st, convertHeadersInit(init));
}
function need(n, args, what) { if (args.length < n) throw TE("Failed to execute '" + what + "': " + n + ' argument' + (n > 1 ? 's' : '') + ' required, but only ' + args.length + ' present.'); }
methods(Headers.prototype, {
    append: [function (name, value) { var st = hs(this); need(2, arguments, 'append'); headersAppend(st, byteString(name), byteString(value)); }, 2],
    'delete': [function (name) {
        var st = hs(this); need(1, arguments, 'delete'); name = byteString(name);
        if (!isHeaderName(name)) throw TE("Invalid name: '" + name + "'");
        if (st.guard === 'immutable') throw TE('Headers are immutable');
        if (st.guard === 'request' && forbiddenRequestHeader(name, '')) return;
        if (st.guard === 'request-no-cors' && !noCorsSafelistedName(name) && name.toLowerCase() !== 'range') return;
        if (!listHas(st.list, name)) return;
        listDelete(st.list, name);
        if (st.guard === 'request-no-cors') removePrivilegedNoCors(st);
    }, 1],
    get: [function (name) {
        var st = hs(this); need(1, arguments, 'get'); name = byteString(name);
        if (!isHeaderName(name)) throw TE("Invalid name: '" + name + "'");
        return listGet(st.list, name);
    }, 1],
    getSetCookie: [function () {
        var st = hs(this), out = [];
        st.list.forEach(function (h) { if (h[0].toLowerCase() === 'set-cookie') out.push(h[1]); });
        return out;
    }, 0],
    has: [function (name) {
        var st = hs(this); need(1, arguments, 'has'); name = byteString(name);
        if (!isHeaderName(name)) throw TE("Invalid name: '" + name + "'");
        return listHas(st.list, name);
    }, 1],
    set: [function (name, value) {
        var st = hs(this); need(2, arguments, 'set'); name = byteString(name); value = normalizeValue(byteString(value));
        if (!isHeaderName(name)) throw TE("Invalid name: '" + name + "'");
        if (!isHeaderValue(value)) throw TE("Invalid value for header '" + name + "'");
        if (st.guard === 'immutable') throw TE('Headers are immutable');
        if (st.guard === 'request' && forbiddenRequestHeader(name, value)) return;
        if (st.guard === 'request-no-cors' && !noCorsSafelisted(name, value)) return;
        if (st.guard === 'response' && forbiddenResponseHeader(name)) return;
        listSet(st.list, name, value);
        if (st.guard === 'request-no-cors') removePrivilegedNoCors(st);
    }, 2],
    forEach: [function (callback, thisArg) {
        var st = hs(this); need(1, arguments, 'forEach');
        if (typeof callback !== 'function') throw TE("Failed to execute 'forEach' on 'Headers': The callback provided as parameter 1 is not a function.");
        var pc = {};
        for (var i = 0; ; i++) {
            var pairs = pairsNow(pc, st.list);
            if (i >= pairs.length) break;
            callback.call(thisArg, pairs[i][1], pairs[i][0], this);
        }
    }, 1]
});
/* (pair iterators: the pairs computed afresh each step, from where it is) */
var IterProto = Object.getPrototypeOf(Object.getPrototypeOf([][Symbol.iterator]()));
var HeadersIteratorProto = Object.create(IterProto);
var HI = new WeakMap();
methods(HeadersIteratorProto, { next: [function () {
    var s = HI.get(this);
    if (!s) throw TE('Illegal invocation');
    var pairs = pairsNow(s.pc || (s.pc = {}), s.st.list);
    if (s.i >= pairs.length) return { value: undefined, done: true };
    var p = pairs[s.i++];
    return { value: s.kind === 'key' ? p[0] : s.kind === 'value' ? p[1] : [p[0], p[1]], done: false };
}, 0] });
Object.defineProperty(HeadersIteratorProto, Symbol.toStringTag, { value: 'Headers Iterator', configurable: true });
function headersIter(kind) {
    return function () { var st = hs(this), it = Object.create(HeadersIteratorProto); HI.set(it, { st: st, i: 0, kind: kind }); return it; };
}
methods(Headers.prototype, { entries: [headersIter('pair'), 0], keys: [headersIter('key'), 0], values: [headersIter('value'), 0] });
Object.defineProperty(Headers.prototype, Symbol.iterator, { value: Headers.prototype.entries, writable: true, configurable: true });
iface('Headers', Headers, 0);

/* ================================================================ bodies */
/* a body: { stream, source (bytes, a Blob, FormData... or null for a stream), length, bytes }.  One made of bytes has
 * no stream until script asks for it (streamOf): reading it whole reads the bytes, and marks it used. */
function bytesStream(bytes) {
    var s = SX.createReadableByteStream(function () { }, function () { return P.resolve(); }, function () { return P.resolve(); });
    var c = SX.controller(s);
    if (bytes.length) SX.readableByteStreamControllerEnqueue(c, bytes.slice());
    SX.readableByteStreamControllerClose(c);
    return s;
}
function bodyFromBytes(bytes, source) { return { stream: null, source: source === undefined ? bytes : source, length: bytes.length, bytes: bytes, used: false, error: null }; }
function streamOf(body) {
    if (!body.stream) {
        if (body.used) { body.stream = bytesStream(new Uint8Array(0)); SX.readableStreamCancel(body.stream, undefined); }
        else {
            body.stream = bytesStream(body.bytes);
            if (body.error) errorStream(body.stream, body.error);
        }
    }
    return body.stream;
}
function blobBytes(o) { return isObject(o) && global.__cyberBlobBytes ? global.__cyberBlobBytes(o) : undefined; }
function isFormData(o) { return isObject(o) && global.FormData && o instanceof global.FormData; }
function isURLSearchParams(o) { return isObject(o) && global.URLSearchParams && o instanceof global.URLSearchParams; }
function isBufferSource(o) {
    return isObject(o) && (o instanceof ArrayBuffer || ArrayBuffer.isView(o) || Object.prototype.toString.call(o) === '[object ArrayBuffer]' ||
        (typeof SharedArrayBuffer !== 'undefined' && o instanceof SharedArrayBuffer));
}
function bufferBytes(o) {
    if (ArrayBuffer.isView(o)) {
        try { return new Uint8Array(o.buffer, o.byteOffset, o.byteLength).slice(); } catch (e) { return new Uint8Array(0); }
    }
    try { return new Uint8Array(o).slice(); } catch (e) { return new Uint8Array(0); }
}
function crlfNormalize(s) { return s.replace(/\r\n|\r|\n/g, '\r\n'); }
function formDataBytes(fd) {
    var boundary = '----formdata-cyber-' + Math.random().toString(16).slice(2) + Math.random().toString(16).slice(2);
    var parts = [];
    var esc = function (s) { return s.replace(/\n/g, '%0A').replace(/\r/g, '%0D').replace(/"/g, '%22'); };
    for (var e of global.FormData.prototype.entries.call(fd)) {
        var name = esc(crlfNormalize(e[0])), v = e[1];
        var by = blobBytes(v);
        if (by !== undefined) {
            parts.push(utf8('--' + boundary + '\r\nContent-Disposition: form-data; name="' + name + '"; filename="' + esc(v.name === undefined ? 'blob' : v.name) +
                '"\r\nContent-Type: ' + (v.type || 'application/octet-stream') + '\r\n\r\n'));
            parts.push(by);
            parts.push(utf8('\r\n'));
        } else {
            parts.push(utf8('--' + boundary + '\r\nContent-Disposition: form-data; name="' + name + '"\r\n\r\n' + crlfNormalize(String(v)) + '\r\n'));
        }
    }
    parts.push(utf8('--' + boundary + '--\r\n'));
    return { bytes: concat(parts), type: 'multipart/form-data; boundary=' + boundary };
}
/* (BodyInit: ReadableStream, Blob, BufferSource, FormData, URLSearchParams or a string) */
function extractBody(object, keepalive) {
    var stream = null, source = null, length = null, type = null, bytes;
    if (SX.isReadableStream(object)) {
        if (keepalive) throw TE('A keepalive request cannot have a ReadableStream body');
        if (SX.isDisturbed(object) || SX.isReadableStreamLocked(object)) throw TE('The ReadableStream is disturbed or locked');
        return { body: { stream: object, source: null, length: null }, type: null };
    }
    /* (a SharedArrayBuffer, or a view of one: not a BufferSource, WebIDL [AllowShared] is not on these) */
    if (typeof SharedArrayBuffer === 'function' && object && typeof object === 'object' && (object instanceof SharedArrayBuffer || (ArrayBuffer.isView(object) && object.buffer instanceof SharedArrayBuffer)))
        throw TE('The provided ArrayBufferView value must not be shared.');
    var by = blobBytes(object);
    if (by !== undefined) {
        bytes = by.slice();
        source = object;
        if (object.type) type = object.type;
    } else if (isBufferSource(object)) {
        bytes = bufferBytes(object);
        source = bytes;
    } else if (isFormData(object)) {
        var f = formDataBytes(object);
        bytes = f.bytes;
        source = object;
        type = f.type;
    } else if (isURLSearchParams(object)) {
        bytes = utf8(object.toString());
        source = bytes;
        type = 'application/x-www-form-urlencoded;charset=UTF-8';
    } else {
        bytes = utf8(usv(object));
        source = bytes;
        type = 'text/plain;charset=UTF-8';
    }
    length = bytes.length;
    return { body: { stream: null, source: source, length: length, bytes: bytes, used: false, error: null }, type: type };
}
function cloneBody(body) {
    if (!body) return null;
    if (!body.stream) return { stream: null, source: body.source, length: body.length, bytes: body.bytes, used: false, error: body.error };
    var t = SX.tee(body.stream, true);
    body.stream = t[0];
    return { stream: t[1], source: body.source, length: body.length, bytes: body.bytes };
}
function unusable(body) { return !!body && (body.stream ? SX.isDisturbed(body.stream) || SX.isReadableStreamLocked(body.stream) : body.used); }
function bodyUsed(body) { return !!body && (body.stream ? SX.isDisturbed(body.stream) : body.used); }
function abortBody(body, e) { if (!body) return; if (body.stream) errorStream(body.stream, e); else body.error = e; }
function errorStream(s, e) {
    if (SX.state(s) !== 'readable') return;
    var c = SX.controller(s);
    try {
        if (global.ReadableByteStreamController && c instanceof global.ReadableByteStreamController) SX.readableByteStreamControllerError(c, e);
        else SX.readableStreamDefaultControllerError(c, e);
    } catch (x) { }
}
/* (fully read a body: its bytes, a promise) */
/* (the bytes in a box with no prototype: a promise resolved with them is never a thenable's, whatever
 * Object.prototype.then is; Fetch "fully read" hands them over by steps, not a promise) */
function boxed(b) { var o = Object.create(null); o.b = b; return o; }
function readAll(body) { return then(readAllBox(body), function (x) { return x.b; }); }
function readAllBox(body) {
    var p = newPromise();
    if (!body) { p.resolve(boxed(new Uint8Array(0))); return p.promise; }
    if (!body.stream) {
        body.used = true;
        if (body.error) p.reject(body.error); else p.resolve(boxed(body.bytes));
        return p.promise;
    }
    var reader;
    try { reader = SX.acquireReader(body.stream); } catch (e) { p.reject(e); return p.promise; }
    var chunks = [];
    var step = function () {
        SX.readerRead(reader, {
            chunkSteps: function (chunk) {
                if (!(chunk instanceof Uint8Array) && !(isObject(chunk) && Object.prototype.toString.call(chunk) === '[object Uint8Array]')) {
                    var e = TE('A body chunk is not a Uint8Array');
                    SX.readableStreamCancel(body.stream, e);
                    p.reject(e);
                    return;
                }
                chunks.push(new Uint8Array(chunk.buffer, chunk.byteOffset, chunk.byteLength));
                then(P.resolve(), step);
            },
            closeSteps: function () { p.resolve(boxed(concat(chunks))); },
            errorSteps: function (e) { p.reject(e); }
        });
    };
    step();
    return p.promise;
}
function parseMultipart(bytes, boundary) {
    var s = latin1(bytes), delim = '--' + boundary, fd = new global.FormData();
    var pos = s.indexOf(delim);
    if (pos < 0) throw TE('Invalid multipart body');
    pos += delim.length;
    for (;;) {
        if (s.substr(pos, 2) === '--') return fd;
        if (s.substr(pos, 2) !== '\r\n') throw TE('Invalid multipart body');
        pos += 2;
        var he = s.indexOf('\r\n\r\n', pos);
        if (he < 0) throw TE('Invalid multipart body');
        var heads = s.slice(pos, he).split('\r\n'), name = null, filename = null, ctype = null;
        heads.forEach(function (line) {
            var c = line.indexOf(':');
            if (c < 0) return;
            var hn = line.slice(0, c).trim().toLowerCase(), hv = line.slice(c + 1).trim();
            if (hn === 'content-disposition') {
                if (!/^form-data\s*(;|$)/i.test(hv)) return;
                var m = /;\s*name="((?:[^"\\]|\\.)*)"/i.exec(hv) || /;\s*name=([^;\s]*)/i.exec(hv);
                if (m) name = m[1];
                m = /;\s*filename="((?:[^"\\]|\\.)*)"/i.exec(hv) || /;\s*filename=([^;\s]*)/i.exec(hv);
                if (m) filename = m[1];
            } else if (hn === 'content-type') ctype = hv;
        });
        if (name === null) throw TE('Invalid multipart body: no name');
        pos = he + 4;
        var end = s.indexOf('\r\n' + delim, pos);
        if (end < 0) throw TE('Invalid multipart body');
        var unesc = function (v) { return utf8Decode(latin1Bytes(v)).replace(/%0A/gi, '\n').replace(/%0D/gi, '\r').replace(/%22/g, '"'); };
        var value = bytes.subarray(pos, end);
        if (filename !== null) fd.append(unesc(name), new global.File([value], unesc(filename), { type: ctype === null ? 'text/plain' : ctype }));
        else fd.append(unesc(name), utf8Decode(value));
        pos = end + 2 + delim.length;
    }
}
var BODY = sharedMap('BODY');    /* Request/Response -> its state, with .body and .headersObj */
function consume(self, kind, state) {
    /* (a body errored already, an aborted fetch's: its promise rejected at once, "fully read" of an errored stream; asked
     * again, the same, as browsers do) */
    if (state.body && state.body.stream && SX.state(state.body.stream) === 'errored') {
        var se = SX.storedError(state.body.stream);
        try { SX.acquireReader(state.body.stream); } catch (e) { }
        return P.reject(se);
    }
    if (state.body && !state.body.stream && state.body.error) { state.body.used = true; return P.reject(state.body.error); }
    if (unusable(state.body)) return P.reject(TE("Failed to execute '" + kind + "': body stream already read"));
    var mimeList = state.headerList;
    /* (bytes shared with clones when there is no stream: their own copy) */
    var shared = !!state.body && !state.body.stream;
    return then(readAllBox(state.body), function (bx) {
        var bytes = bx.b;
        switch (kind) {
        case 'arrayBuffer': return !shared && bytes.buffer.byteLength === bytes.length ? bytes.buffer : bytes.slice().buffer;
        case 'bytes': return shared ? bytes.slice() : bytes;
        case 'blob': { var mt = extractMime(mimeList), t = mt ? serializeMime(mt) : ''; return global.__cyberMakeBlob ? global.__cyberMakeBlob(bytes, t) : new global.Blob([bytes], { type: t }); }
        case 'json': return JSON.parse(utf8Decode(bytes));
        case 'text': return utf8Decode(bytes);
        case 'formData': {
            var m = extractMime(mimeList);
            if (m && essence(m) === 'multipart/form-data') {
                if (!m.params.has('boundary')) throw TE('Missing boundary');
                return parseMultipart(bytes, m.params.get('boundary'));
            }
            if (m && essence(m) === 'application/x-www-form-urlencoded') {
                var fd = new global.FormData();
                new global.URLSearchParams(utf8Decode(bytes)).forEach(function (v, k) { fd.append(k, v); });
                return fd;
            }
            throw TE('Could not parse content as FormData.');
        }
        }
    });
}
function bodyMixin(proto, stateOf) {
    getters(proto, {
        body: function () {
            var s = stateOf(this);
            if (!s.body) return null;
            var used = !s.body.stream && s.body.used, st = streamOf(s.body);
            /* (a body consumed before its stream was asked for: that stream disturbed and locked, as reading it made it) */
            if (used && st && !SX.isReadableStreamLocked(st)) { try { var rd = SX.acquireReader(st); SX.readerRead(rd, { chunkSteps: function () { }, closeSteps: function () { }, errorSteps: function () { } }); } catch (e) { } }
            return st;
        },
        bodyUsed: function () { var s = stateOf(this); return bodyUsed(s.body); }
    });
    ['arrayBuffer', 'blob', 'bytes', 'formData', 'json', 'text'].forEach(function (k) {
        var m = {};
        m[k] = [function () {
            var s;
            try { s = stateOf(this); } catch (e) { return P.reject(e); }
            return consume(this, k, s);
        }, 0];
        methods(proto, m);
    });
    /* (textStream(): the body decoded as UTF-8, a stream of strings; the body is read at once (used), Fetch "textStream") */
    methods(proto, { textStream: [function () {
        var s = stateOf(this);
        var RS = global.ReadableStream;
        if (!s.body) return new RS({ start: function (c) { c.close(); } });
        var rs = streamOf(s.body);
        if (bodyUsed(s.body) || rs.locked) throw new TypeError("Failed to execute 'textStream': body stream already read");
        var reader = rs.getReader(), dec = new global.TextDecoder(), first = reader.read();
        first.catch(function () { });
        return new RS({
            pull: function (c) {
                var step = function () {
                    var p = first || reader.read();
                    first = null;
                    return p.then(function (r) {
                        if (r.done) { var t = dec.decode(); if (t) c.enqueue(t); c.close(); return; }
                        var t2 = dec.decode(r.value, { stream: true });
                        if (t2) c.enqueue(t2); else return step();
                    });
                };
                return step();
            },
            cancel: function (why) { return reader.cancel(why); }
        });
    }, 0] });
}

/* ================================================================ URLs, origins, sites */
function parseURL(s, base) { try { return base === undefined ? new global.URL(s) : new global.URL(s, base); } catch (e) { return null; } }
function envURL() {
    try { if (global.document && global.document.baseURI) return global.document.baseURI; } catch (e) { }
    return String(global.location && global.location.href);
}
function docURL() {
    try {
        var d = global.document;
        if (d) {
            var u = d.URL;
            /* (about:blank and srcdoc: the document they inherit from) */
            var w = global;
            while ((u === 'about:blank' || u === 'about:srcdoc') && w.parent && w.parent !== w) {
                try { w = w.parent; u = w.document.URL; } catch (e) { break; }
            }
            return u;
        }
    } catch (e) { }
    return String(global.location && global.location.href);
}
function envOrigin() {
    try { return String((global.__cyberOriginGet ? global.__cyberOriginGet() : global.location.origin)); } catch (e) { return 'null'; }
}
function urlOrigin(u) {
    if (u.protocol === 'blob:') { var inner = parseURL(u.pathname); return inner && (inner.protocol === 'http:' || inner.protocol === 'https:') ? inner.origin : 'null'; }
    return u.protocol === 'http:' || u.protocol === 'https:' || u.protocol === 'ws:' || u.protocol === 'wss:' ? u.origin : 'null';
}
function sameOrigin(a, b) { return a !== 'null' && a === b; }
/* (registrable domains: the last two labels, enough for web-platform.test's hosts and IPs as themselves) */
function siteOf(origin) {
    if (origin === 'null') return null;
    var m = /^([a-z]+):\/\/(\[[^\]]*\]|[^:/]*)/.exec(origin);
    if (!m) return null;
    var host = m[2];
    if (/^\d+\.\d+\.\d+\.\d+$/.test(host) || host[0] === '[') return m[1] + '://' + host;
    var labels = host.split('.');
    return m[1] + '://' + labels.slice(-2).join('.');
}
function sameSite(a, b) { var x = siteOf(a), y = siteOf(b); return x !== null && x === y; }
function trustworthy(u) {
    if (u.protocol === 'https:' || u.protocol === 'wss:' || u.protocol === 'file:' || u.protocol === 'data:' || u.protocol === 'about:') return true;
    var h = u.hostname;
    return h === 'localhost' || /\.localhost$/.test(h) || /^127\.\d+\.\d+\.\d+$/.test(h) || h === '[::1]';
}
function trustworthyOrigin(o) { var u = parseURL(o); return !!u && trustworthy(u); }
var BAD_PORTS = [0, 1, 7, 9, 11, 13, 15, 17, 19, 20, 21, 22, 23, 25, 37, 42, 43, 53, 69, 77, 79, 87, 95, 101, 102, 103, 104, 109, 110, 111, 113,
    115, 117, 119, 123, 135, 137, 139, 143, 161, 179, 389, 427, 465, 512, 513, 514, 515, 526, 530, 531, 532, 540, 548, 554, 556, 563, 587,
    601, 636, 989, 990, 993, 995, 1719, 1720, 1723, 2049, 3659, 4045, 4190, 5060, 5061, 6000, 6566, 6665, 6666, 6667, 6668, 6669, 6679, 6697, 10080];
function badPort(u) { return (u.protocol === 'http:' || u.protocol === 'https:' || u.protocol === 'ws:' || u.protocol === 'wss:') && u.port !== '' && BAD_PORTS.indexOf(Number(u.port)) >= 0; }

/* ---- referrers (Referrer Policy 8.3) ---- */
var POLICIES = ['', 'no-referrer', 'no-referrer-when-downgrade', 'same-origin', 'origin', 'strict-origin', 'origin-when-cross-origin',
    'strict-origin-when-cross-origin', 'unsafe-url'];
/* (a document's referrer policy: its last valid <meta name=referrer>, else its Referrer-Policy header; an about:srcdoc or
 * about:blank one has its parent's) */
function docPolicyOf(w) {
    var d = w.document, pol = '';
    if (d && d.querySelectorAll) {
        var ms = d.querySelectorAll('meta[name="referrer" i]');
        for (var i = 0; i < ms.length; i++) {
            /* (one whose post-insertion steps have not run yet: not in effect, dom_api.c) */
            try { if (typeof w.__cyberMetaPending === 'function' && w.__cyberMetaPending(ms[i])) continue; } catch (e) { }
            var c = (ms[i].getAttribute('content') || '').trim().toLowerCase();
            var legacy = { never: 'no-referrer', 'default': 'strict-origin-when-cross-origin', always: 'unsafe-url', 'origin-when-crossorigin': 'origin-when-cross-origin' };
            if (legacy[c]) c = legacy[c];
            if (c && POLICIES.indexOf(c) > 0) pol = c;
        }
    }
    if (pol) return pol;
    try { if (typeof w.__cyberReferrerPolicy === 'function') pol = w.__cyberReferrerPolicy(); } catch (e) { }
    if (pol) return pol;
    /* (a worker: its script response's policy, worker_api.c) */
    if (typeof w.__cyberWorkerReferrerPolicy === 'string' && w.__cyberWorkerReferrerPolicy) return w.__cyberWorkerReferrerPolicy;
    var u = d ? d.URL : '';
    if ((u === 'about:srcdoc' || u === 'about:blank') && w.parent && w.parent !== w) {
        try { return docPolicyOf(w.parent); } catch (e) { }
    }
    return '';
}
/* (an element's request's referrer policy and referrer source, "policy|URL" ("-": none): its referrerpolicy, else its
 * document's policy; the document's URL, an about:srcdoc or about:blank one's creator's, Referrer Policy 8.3 and HTML;
 * dom_note_request) */
Object.defineProperty(global, '__cyberReferrerInfo', { configurable: true, value: function (el) {
    try {
        var d = el && el.ownerDocument || global.document, w = d && d.defaultView || global;
        var pol = '', a = el && el.getAttribute ? el.getAttribute('referrerpolicy') : null;
        if (a) { a = String(a).toLowerCase(); if (POLICIES.indexOf(a) > 0) pol = a; }
        if (!pol) pol = docPolicyOf(w) || 'strict-origin-when-cross-origin';
        var u = d ? d.URL : '', ww = w;
        while ((u === 'about:blank' || u === 'about:srcdoc') && ww.parent && ww.parent !== ww) {
            try { ww = ww.parent; u = ww.document.URL; } catch (e) { return pol + '|-'; }
        }
        if (!/^https?:/i.test(u) || w.origin === 'null') return pol + '|-';
        var h = u.indexOf('#');
        return pol + '|' + (h < 0 ? u : u.slice(0, h));
    } catch (e) { return ''; }
} });
function docPolicy() {
    try { return docPolicyOf(global); } catch (e) { return ''; }
}
function stripReferrer(u, originOnly) {
    if (!u || u.protocol === 'about:' || u.protocol === 'blob:' || u.protocol === 'data:' || u.protocol === 'javascript:') return null;
    var c = new global.URL(u.href);
    c.username = ''; c.password = ''; c.hash = '';
    if (originOnly) { c.pathname = '/'; c.search = ''; }
    return c.href;
}
function determineReferrer(req) {
    var policy = req.referrerPolicy || 'strict-origin-when-cross-origin';
    var src = req.referrer === 'client' ? parseURL(docURL()) : req.referrer;
    if (!src) return 'no-referrer';
    var refURL = stripReferrer(src, false), refOrigin = stripReferrer(src, true);
    if (refURL === null) return 'no-referrer';
    if (refURL.length > 4096) refURL = refOrigin;
    var cur = req.urlList[req.urlList.length - 1];
    var so = sameOrigin(urlOrigin(parseURL(refURL)), urlOrigin(cur));
    var downgrade = trustworthy(parseURL(refURL)) && !trustworthy(cur);
    switch (policy) {
    case 'no-referrer': return 'no-referrer';
    case 'origin': return parseURL(refOrigin);
    case 'unsafe-url': return parseURL(refURL);
    case 'strict-origin': return downgrade ? 'no-referrer' : parseURL(refOrigin);
    case 'same-origin': return so ? parseURL(refURL) : 'no-referrer';
    case 'origin-when-cross-origin': return so ? parseURL(refURL) : parseURL(refOrigin);
    case 'no-referrer-when-downgrade': return downgrade ? 'no-referrer' : parseURL(refURL);
    default: return so ? parseURL(refURL) : downgrade ? 'no-referrer' : parseURL(refOrigin);
    }
}

/* ---- data: URLs (Fetch 4.2.3) ---- */
function percentDecodeBytes(b) {
    /* (no % in it: as it is) */
    if (b instanceof Uint8Array && b.indexOf(37) < 0) return b;
    var out = [], i = 0;
    var hex = function (c) { return (c >= 48 && c <= 57) || (c >= 65 && c <= 70) || (c >= 97 && c <= 102); };
    for (; i < b.length; i++) {
        if (b[i] === 37 && i + 2 < b.length && hex(b[i + 1]) && hex(b[i + 2])) {
            out.push(parseInt(String.fromCharCode(b[i + 1], b[i + 2]), 16));
            i += 2;
        } else out.push(b[i]);
    }
    return new Uint8Array(out);
}
function forgivingBase64(s) {
    if (typeof __cyberB64Decode === 'function') { var nb = __cyberB64Decode(s, true); return nb === null ? null : new Uint8Array(nb); }
    s = s.replace(/[\t\n\f\r ]/g, '');
    if (s.length % 4 === 0) s = s.replace(/==?$/, '');
    if (s.length % 4 === 1 || /[^A-Za-z0-9+/]/.test(s)) return null;
    var A = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/', out = [], buf = 0, bits = 0;
    for (var i = 0; i < s.length; i++) {
        buf = (buf << 6) | A.indexOf(s[i]);
        bits += 6;
        if (bits >= 8) { bits -= 8; out.push((buf >> bits) & 0xff); }
    }
    return new Uint8Array(out);
}
function processDataURL(u) {
    var input = u.href;
    var hash = input.indexOf('#');
    if (hash >= 0) input = input.slice(0, hash);
    input = input.slice(5).replace(/^[\t\n\f\r ]+|[\t\n\f\r ]+$/g, '');
    var comma = input.indexOf(',');
    if (comma < 0) return null;
    var mime = input.slice(0, comma).replace(/^[\t\n\f\r ]+|[\t\n\f\r ]+$/g, '');
    var body = percentDecodeBytes(utf8(input.slice(comma + 1)));
    var m = /;[\x20]*base64$/i.exec(mime);
    if (m) {
        body = forgivingBase64(latin1(body));
        if (!body) return null;
        mime = mime.slice(0, mime.length - 6).replace(/\x20+$/, '');
        mime = mime.slice(0, mime.length - 1);
    }
    if (mime[0] === ';') mime = 'text/plain' + mime;
    var mt = parseMime(mime) || parseMime('text/plain;charset=US-ASCII');
    return { mime: mt, body: body };
}

/* ================================================================ Request */
var RQ = sharedMap('RQ');
function rq(r) { var s = RQ.get(r); if (!s) throw TE('Illegal invocation'); return s; }
function newRequestState(url) {
    return { method: 'GET', urlList: [url], headerList: [], unsafe: false, body: null, client: true, window: 'client', priority: 'auto',
        origin: 'client', referrer: 'client', referrerPolicy: '', mode: 'no-cors', credentials: 'same-origin', cache: 'default',
        redirect: 'follow', integrity: '', keepalive: false, reloadNavigation: false, historyNavigation: false, useCorsPreflight: false,
        tainting: 'basic', taintedOrigin: false, redirectCount: 0, destination: '', duplex: 'half' };
}
function cloneRequestState(r) {
    var c = Object.assign({}, r);
    c.urlList = r.urlList.slice();
    c.headerList = r.headerList.map(function (h) { return h.slice(); });
    c.body = cloneBody(r.body);
    return c;
}
function normalizeMethod(m) {
    var u = m.toUpperCase();
    return ['DELETE', 'GET', 'HEAD', 'OPTIONS', 'POST', 'PUT'].indexOf(u) >= 0 ? u : m;
}
var INIT_KEYS = ['body', 'cache', 'credentials', 'duplex', 'headers', 'integrity', 'keepalive', 'method', 'mode', 'priority', 'redirect',
    'referrer', 'referrerPolicy', 'signal', 'window'];
function convertRequestInit(init) {
    if (init === undefined || init === null) return {};
    if (!isObject(init)) throw TE("Failed to construct 'Request': The provided value is not of type 'RequestInit'.");
    var o = {}, v;
    v = init.body; if (v !== undefined) o.body = v;
    v = init.cache; if (v !== undefined) o.cache = idlEnum(v, ['default', 'no-store', 'reload', 'no-cache', 'force-cache', 'only-if-cached'], 'RequestCache');
    v = init.credentials; if (v !== undefined) o.credentials = idlEnum(v, ['omit', 'same-origin', 'include'], 'RequestCredentials');
    v = init.duplex; if (v !== undefined) o.duplex = idlEnum(v, ['half'], 'RequestDuplex');
    v = init.headers; if (v !== undefined) o.headers = HS.has(v) ? v : convertHeadersInit(v);
    v = init.integrity; if (v !== undefined) o.integrity = String(v);
    v = init.keepalive; if (v !== undefined) o.keepalive = !!v;
    v = init.method; if (v !== undefined) o.method = byteString(v);
    v = init.mode; if (v !== undefined) o.mode = idlEnum(v, ['navigate', 'same-origin', 'no-cors', 'cors'], 'RequestMode');
    v = init.priority; if (v !== undefined) o.priority = idlEnum(v, ['high', 'low', 'auto'], 'RequestPriority');
    v = init.redirect; if (v !== undefined) o.redirect = idlEnum(v, ['follow', 'error', 'manual'], 'RequestRedirect');
    v = init.referrer; if (v !== undefined) o.referrer = usv(v);
    v = init.referrerPolicy; if (v !== undefined) o.referrerPolicy = idlEnum(v, POLICIES, 'ReferrerPolicy');
    v = init.signal;
    if (v !== undefined) {
        if (v !== null && !(global.AbortSignal && v instanceof global.AbortSignal)) throw TE("Failed to read the 'signal' property from 'RequestInit': Failed to convert value to 'AbortSignal'.");
        o.signal = v;
    }
    if ('window' in init) { v = init.window; if (v !== undefined) o.window = v; }
    return o;
}
function dependentSignal(src) {
    var c = new global.AbortController();
    if (src) {
        if (global.AbortSignal.any) return global.AbortSignal.any([src]);
        if (src.aborted) c.abort(src.reason);
        else src.addEventListener('abort', function () { c.abort(src.reason); });
    }
    return c.signal;
}
/* (a proxy of a body: a new stream reading the old, which is disturbed at once) */
function proxyBody(body) {
    var reader = SX.acquireReader(streamOf(body));
    var first = newPromise();
    var readOne = function () {
        var p = newPromise();
        SX.readerRead(reader, {
            chunkSteps: function (c) { p.resolve({ value: c, done: false }); },
            closeSteps: function () { p.resolve({ done: true }); },
            errorSteps: function (e) { p.reject(e); }
        });
        return p.promise;
    };
    var pending = readOne();
    var s = new global.ReadableStream({
        pull: function (c) {
            var p = pending;
            pending = null;
            return then(p || readOne(), function (r) { if (r.done) c.close(); else c.enqueue(r.value); });
        },
        cancel: function (reason) { return SX.readableStreamCancel(streamOf(body), reason); }
    });
    then(first.promise, null, function () { });
    return { stream: s, source: body.source, length: body.length, bytes: body.bytes };
}
function Request(input, init) {
    if (!new.target) throw TE("Failed to construct 'Request': Please use the 'new' operator, this DOM object constructor cannot be called as a function.");
    need(1, arguments, 'Request');
    var inputState = RQ.get(input);
    if (!inputState) input = usv(input);
    var o = convertRequestInit(init);
    var request, fallbackMode = null, signal = null, base = envURL(), origin = envOrigin();
    if (!inputState) {
        var parsed = parseURL(input, base);
        if (!parsed) throw TE("Failed to construct 'Request': Failed to parse URL from " + input);
        if (parsed.username || parsed.password) throw TE("Failed to construct 'Request': Request cannot be constructed from a URL that includes credentials: " + input);
        request = newRequestState(parsed);
        fallbackMode = 'cors';
    } else {
        request = inputState;
        signal = SIG.get(input);
    }
    var window = 'client';
    if (o.window !== undefined && o.window !== null) throw TE("Failed to construct 'Request': 'window' must be null");
    if ('window' in o) window = 'no-window';
    var r = Object.assign({}, request);
    r.urlList = request.urlList.slice();
    r.headerList = request.headerList.map(function (h) { return h.slice(); });
    r.unsafe = true;
    r.window = window;
    /* (the request's origin carried over: a navigation's a service worker passes through, its initiator's) */
    r.origin = request.origin || 'client';
    r.taintedOrigin = false;
    r.redirectCount = 0;
    r.tainting = 'basic';
    var nonEmpty = Object.keys(o).length > 0;
    if (nonEmpty) {
        if (r.mode === 'navigate') r.mode = 'same-origin';
        r.reloadNavigation = false;
        r.historyNavigation = false;
        r.origin = 'client';
        r.referrer = 'client';
        r.referrerPolicy = '';
        r.urlList = [r.urlList[r.urlList.length - 1]];
    }
    if (o.referrer !== undefined) {
        if (o.referrer === '') r.referrer = 'no-referrer';
        else {
            var pr = parseURL(o.referrer, base);
            if (!pr) throw TE("Failed to construct 'Request': Referrer '" + o.referrer + "' is not a valid URL.");
            if ((pr.protocol === 'about:' && pr.pathname === 'client') || !sameOrigin(urlOrigin(pr), origin)) r.referrer = 'client';
            else r.referrer = pr;
        }
    }
    if (o.referrerPolicy !== undefined) r.referrerPolicy = o.referrerPolicy;
    var mode = o.mode !== undefined ? o.mode : fallbackMode;
    if (mode === 'navigate') throw TE("Failed to construct 'Request': Cannot construct a Request with a RequestInit whose mode member is set as 'navigate'.");
    if (mode !== null) r.mode = mode;
    if (o.credentials !== undefined) r.credentials = o.credentials;
    if (o.cache !== undefined) r.cache = o.cache;
    if (r.cache === 'only-if-cached' && r.mode !== 'same-origin') throw TE("Failed to construct 'Request': 'only-if-cached' can be set only with 'same-origin' mode");
    if (o.redirect !== undefined) r.redirect = o.redirect;
    if (o.integrity !== undefined) r.integrity = o.integrity;
    if (o.keepalive !== undefined) r.keepalive = o.keepalive;
    if (o.method !== undefined) {
        var m = o.method;
        if (!TOKEN.test(m)) throw TE("Failed to construct 'Request': '" + m + "' is not a valid HTTP method.");
        if (forbiddenMethod(m)) throw TE("Failed to construct 'Request': '" + m + "' HTTP method is unsupported.");
        r.method = normalizeMethod(m);
    }
    if (o.signal !== undefined) signal = o.signal;
    if (o.priority !== undefined) r.priority = o.priority;
    RQ.set(this, r);
    SIG.set(this, dependentSignal(signal));
    var hst = { list: r.headerList, guard: 'request' };
    var headers = Object.create(Headers.prototype);
    HS.set(headers, hst);
    HOBJ.set(this, headers);
    if (r.mode === 'no-cors') {
        if (!safeMethod(r.method)) throw TE("Failed to construct 'Request': '" + r.method + "' is unsupported in no-cors mode.");
        hst.guard = 'request-no-cors';
    }
    if (nonEmpty) {
        var hl = hst.list.map(function (h) { return h.slice(); });
        var src = o.headers !== undefined ? o.headers : null;
        hst.list.length = 0;
        if (src && HS.has(src)) HS.get(src).list.forEach(function (h) { headersAppend(hst, h[0], h[1]); });
        else if (src) fillHeaders(hst, src);
        else hl.forEach(function (h) { headersAppend(hst, h[0], h[1]); });
    }
    var inputBody = inputState ? inputState.body : null;
    if (((o.body !== undefined && o.body !== null) || inputBody) && (r.method === 'GET' || r.method === 'HEAD'))
        throw TE("Failed to construct 'Request': Request with GET/HEAD method cannot have body.");
    var initBody = null;
    if (o.body !== undefined && o.body !== null) {
        var ex = extractBody(o.body, r.keepalive);
        initBody = ex.body;
        if (ex.type !== null && !listHas(hst.list, 'content-type')) listAppend(hst.list, 'Content-Type', ex.type);
    }
    var ioBody = initBody || inputBody;
    if (ioBody && ioBody.source === null) {
        if (initBody && o.duplex === undefined) throw TE("Failed to construct 'Request': The duplex member must be specified for a request with a streaming body");
        if (r.mode !== 'same-origin' && r.mode !== 'cors') throw TE("Failed to construct 'Request': If request is made from ReadableStream, mode should be \"same-origin\" or \"cors\"");
        r.useCorsPreflight = true;
    }
    var finalBody = ioBody;
    if (!initBody && inputBody) {
        if (unusable(inputBody)) throw TE("Failed to construct 'Request': Cannot construct a Request with a Request object that has already been used.");
        finalBody = proxyBody(inputBody);
    }
    r.body = finalBody;
}
var SIG = sharedMap('SIG'), HOBJ = sharedMap('HOBJ');
function requestURLString(u) { return u.href; }
getters(Request.prototype, {
    method: function () { return rq(this).method; },
    url: function () { var r = rq(this); return requestURLString(r.urlList[0]); },
    headers: function () { rq(this); return HOBJ.get(this); },
    destination: function () { return rq(this).destination; },
    referrer: function () {
        var r = rq(this);
        return r.referrer === 'no-referrer' ? '' : r.referrer === 'client' ? 'about:client' : r.referrer.href;
    },
    referrerPolicy: function () { return rq(this).referrerPolicy; },
    mode: function () { return rq(this).mode; },
    credentials: function () { return rq(this).credentials; },
    cache: function () { return rq(this).cache; },
    redirect: function () { return rq(this).redirect; },
    integrity: function () { return rq(this).integrity; },
    keepalive: function () { return rq(this).keepalive; },
    isReloadNavigation: function () { return rq(this).reloadNavigation; },
    isHistoryNavigation: function () { return rq(this).historyNavigation; },
    signal: function () { rq(this); return SIG.get(this); },
    duplex: function () { rq(this); return 'half'; }
});
function requestStateForBody(self) {
    var r = rq(self);
    return { get body() { return r.body; }, headerList: r.headerList };
}
bodyMixin(Request.prototype, requestStateForBody);
methods(Request.prototype, { clone: [function () {
    var r = rq(this);
    if (unusable(r.body)) throw TE("Failed to execute 'clone' on 'Request': Request body is already used");
    var c = cloneRequestState(r);
    var o = Object.create(Request.prototype);
    RQ.set(o, c);
    var h = Object.create(Headers.prototype);
    HS.set(h, { list: c.headerList, guard: HS.get(HOBJ.get(this)).guard });
    HOBJ.set(o, h);
    SIG.set(o, dependentSignal(SIG.get(this)));
    return o;
}, 0] });
iface('Request', Request, 1);

/* ================================================================ Response */
var RS = sharedMap('RS');
function rs(r) { var s = RS.get(r); if (!s) throw TE('Illegal invocation'); return s; }
/* (an internal response: { type, status, statusText, headerList, urlList, body, ... }; a filtered one shows only part of it) */
function newResponseState() {
    return { type: 'default', status: 200, statusText: '', headerList: [], urlList: [], body: null, aborted: false };
}
function networkError(why) { var r = newResponseState(); r.type = 'error'; r.status = 0; r.error = why || 'network error'; return r; }
function makeResponseObject(state, guard) {
    var o = Object.create(Response.prototype);
    RS.set(o, state);
    var h = Object.create(Headers.prototype);
    HS.set(h, { list: state.headerList, guard: guard });
    HOBJ.set(o, h);
    return o;
}
function initializeResponse(self, state, init, body) {
    if (init.status < 200 || init.status > 599) throw new RangeError("Failed to construct 'Response': The status provided (" + init.status + ') is outside the range [200, 599].');
    if (!/^[\t\x20-\x7e\x80-\xff]*$/.test(init.statusText)) throw TE("Failed to construct 'Response': Invalid statusText");
    state.status = init.status;
    state.statusText = init.statusText;
    var hst = HS.get(HOBJ.get(self));
    if (init.headers !== undefined) {
        if (HS.has(init.headers)) HS.get(init.headers).list.forEach(function (h) { headersAppend(hst, h[0], h[1]); });
        else fillHeaders(hst, init.headers);
    }
    if (body) {
        if (nullBodyStatus(state.status)) throw TE("Failed to construct 'Response': Response with null body status cannot have body");
        state.body = body.body;
        if (body.type !== null && !listHas(state.headerList, 'content-type')) listAppend(state.headerList, 'Content-Type', body.type);
    }
}
function convertResponseInit(init) {
    if (init === undefined || init === null) return { status: 200, statusText: '' };
    if (!isObject(init)) throw TE("Failed to construct 'Response': The provided value is not of type 'ResponseInit'.");
    var o = { status: 200, statusText: '' }, v;
    v = init.headers; if (v !== undefined) o.headers = HS.has(v) ? v : convertHeadersInit(v);
    v = init.status; if (v !== undefined) { v = Number(v); v = isFinite(v) ? ((Math.trunc(v) % 65536) + 65536) % 65536 : 0; o.status = v; }
    v = init.statusText; if (v !== undefined) o.statusText = byteString(v);
    return o;
}
function Response(body, init) {
    if (!new.target) throw TE("Failed to construct 'Response': Please use the 'new' operator, this DOM object constructor cannot be called as a function.");
    var bodyArg = body === undefined ? null : body;
    var ex = bodyArg !== null ? extractBody(bodyArg, false) : null;
    var o = convertResponseInit(init);
    var state = newResponseState();
    RS.set(this, state);
    var h = Object.create(Headers.prototype);
    HS.set(h, { list: state.headerList, guard: 'response' });
    HOBJ.set(this, h);
    initializeResponse(this, state, o, ex);
}
function respURL(s) {
    if (!s.urlList.length) return '';
    var u = new global.URL(s.urlList[s.urlList.length - 1].href);
    u.hash = '';
    return u.href;
}
getters(Response.prototype, {
    type: function () { return rs(this).type; },
    url: function () { return respURL(rs(this)); },
    redirected: function () { return rs(this).urlList.length > 1; },
    status: function () { return rs(this).status; },
    ok: function () { var s = rs(this).status; return s >= 200 && s <= 299; },
    statusText: function () { return rs(this).statusText; },
    headers: function () { rs(this); return HOBJ.get(this); }
});
bodyMixin(Response.prototype, function (self) { return rs(self); });
methods(Response.prototype, { clone: [function () {
    var s = rs(this);
    if (unusable(s.body)) throw TE("Failed to execute 'clone' on 'Response': Response body is already used");
    var c = Object.assign({}, s);
    c.headerList = s.headerList.map(function (h) { return h.slice(); });
    c.urlList = s.urlList.slice();
    c.body = cloneBody(s.body);
    if (s.internal) {
        c.internal = Object.assign({}, s.internal);
        c.internal.body = c.body;
    }
    return makeResponseObject(c, HS.get(HOBJ.get(this)).guard);
}, 0] });
methods(Response, {
    error: [function () { return makeResponseObject(networkError(), 'immutable'); }, 0],
    redirect: [function (url, status) {
        need(1, arguments, 'redirect');
        var parsed = parseURL(usv(url), envURL());
        if (!parsed) throw TE("Failed to execute 'redirect' on 'Response': Failed to parse URL from " + url);
        status = status === undefined ? 302 : ((Math.trunc(Number(status)) || 0) % 65536 + 65536) % 65536;
        if (!redirectStatus(status)) throw new RangeError("Failed to execute 'redirect' on 'Response': Invalid status code");
        var s = newResponseState();
        s.status = status;
        s.headerList.push(['Location', parsed.href]);
        return makeResponseObject(s, 'immutable');
    }, 1],
    json: [function (data, init) {
        need(1, arguments, 'json');
        var text = JSON.stringify(data);
        if (text === undefined) throw TE("Failed to execute 'json' on 'Response': The data is not JSON serializable");
        var o = convertResponseInit(init);
        var s = newResponseState();
        var r = makeResponseObject(s, 'response');
        var bytes = utf8(text);
        initializeResponse(r, s, o, { body: bodyFromBytes(bytes), type: 'application/json' });
        return r;
    }, 1]
});
iface('Response', Response, 0);

/* ================================================================ fetch */
var preflightCache = [];    /* { key, method | header, expires } */
function cacheKey(req, url) { return serializedOrigin(req) + ' ' + url.href + ' ' + (req.credentials === 'include'); }
function cacheMatch(req, kind, value) {
    var key = cacheKey(req, req.urlList[req.urlList.length - 1]), now = Date.now();
    return preflightCache.some(function (e) {
        if (e.key !== key || e.expires < now || e.kind !== kind) return false;
        return kind === 'method' ? (e.value === value || (e.value === '*' && req.credentials !== 'include')) : (e.value === value.toLowerCase() || (e.value === '*' && req.credentials !== 'include'));
    });
}
function cacheAdd(req, kind, value, maxAge) {
    var key = cacheKey(req, req.urlList[req.urlList.length - 1]);
    preflightCache = preflightCache.filter(function (e) { return !(e.key === key && e.kind === kind && e.value === value); });
    preflightCache.push({ key: key, kind: kind, value: kind === 'header' ? value.toLowerCase() : value, expires: Date.now() + maxAge * 1000 });
}
function cacheClear(req) {
    var key = cacheKey(req, req.urlList[req.urlList.length - 1]);
    preflightCache = preflightCache.filter(function (e) { return e.key !== key; });
}
function serializedOrigin(req) { return req.taintedOrigin ? 'null' : req.origin; }
function corsCheck(req, resp) {
    var origin = listGet(resp.headerList, 'access-control-allow-origin');
    if (origin === null) return false;
    if (req.credentials !== 'include' && origin === '*') return true;
    if (serializedOrigin(req) !== origin) return false;
    if (req.credentials !== 'include') return true;
    return listGet(resp.headerList, 'access-control-allow-credentials') === 'true';
}
function currentURL(req) { return req.urlList[req.urlList.length - 1]; }
function parseHead(bytes) {
    var s = latin1(new Uint8Array(bytes));
    var lines = s.split(/\r?\n/);
    var m = /^HTTP\/[\d.]+\s+(\d+)\s?(.*)$/.exec(lines[0] || '');
    var out = { statusText: m ? m[2] : '', headerList: [] };
    for (var i = 1; i < lines.length; i++) {
        var l = lines[i];
        if (l === '') continue;
        if ((l[0] === ' ' || l[0] === '\t') && out.headerList.length) { out.headerList[out.headerList.length - 1][1] += ' ' + trimHttpTabSpace(l); continue; }
        var c = l.indexOf(':');
        if (c <= 0) continue;
        out.headerList.push([l.slice(0, c).trim(), trimHttpTabSpace(l.slice(c + 1))]);
    }
    return out;
}
/* HTTP-network-or-cache fetch, one hop: the request's headers and the ones the browser adds */
function networkFetch(req, preflight, ctl) {
    var url = currentURL(req);
    var hl = req.headerList.map(function (h) { return h.slice(); });
    var includeCredentials = !preflight && (req.credentials === 'include' || (req.credentials === 'same-origin' && req.tainting === 'basic'));
    if (req.referrer !== 'no-referrer' && req.referrer !== 'client' && req.referrer) hl.push(['Referer', req.referrer.href]);
    var so = serializedOrigin(req);
    if (req.tainting === 'cors' || (req.fedcm && req.fedcm.origin)) hl.push(['Origin', so]);
    else if (req.method !== 'GET' && req.method !== 'HEAD') {
        var o = so;
        switch (req.referrerPolicy) {
        case 'no-referrer': o = 'null'; break;
        case 'no-referrer-when-downgrade': case 'strict-origin': case 'strict-origin-when-cross-origin': case '':
            if (trustworthyOrigin(so) && !trustworthy(url)) o = 'null';
            break;
        case 'same-origin': if (!sameOrigin(so, urlOrigin(url))) o = 'null'; break;
        }
        hl.push(['Origin', o]);
    }
    if (trustworthy(url)) {
        hl.push(['Sec-Fetch-Dest', req.destination || 'empty']);
        hl.push(['Sec-Fetch-Mode', req.mode]);
        var site = 'same-origin';
        if (req.taintedOrigin) site = 'cross-site';
        else if (req.fedcm && req.fedcm.site) site = req.fedcm.site;
        else for (var i = 0; i < req.urlList.length; i++) {
            var uo = urlOrigin(req.urlList[i]);
            if (sameOrigin(uo, req.origin)) continue;
            site = 'cross-site';
            if (!sameSite(req.origin, uo)) break;
            site = 'same-site';
        }
        hl.push(['Sec-Fetch-Site', site]);
    }
    var cache = req.cache;
    if (cache === 'default' && ['if-modified-since', 'if-none-match', 'if-unmodified-since', 'if-match', 'if-range'].some(function (n) { return listHas(hl, n); })) cache = 'no-store';
    if (cache === 'no-cache' && !listHas(hl, 'cache-control')) hl.push(['Cache-Control', 'max-age=0']);
    if (cache === 'no-store' || cache === 'reload') {
        if (!listHas(hl, 'pragma')) hl.push(['Pragma', 'no-cache']);
        if (!listHas(hl, 'cache-control')) hl.push(['Cache-Control', 'no-cache']);
    }
    /* (the cache mode, for the network process's HTTP cache: X-Cyber-Cache, never sent) */
    /* (and the page's clock: its timers', which a stored response ages by) */
    hl.push(['X-Cyber-Cache', cache + ' ' + Math.floor(dateNow())]);
    if (listHas(hl, 'range')) hl.push(['Accept-Encoding', 'identity']);
    if (!listHas(hl, 'accept')) hl.push(['Accept', '*/*']);
    {
        var edk = sigKeys(req.integrity);
        if (edk.length && !listHas(hl, 'accept-signature'))
            hl.push(['Accept-Signature', edk.map(function (k, i) { return 'sig' + i + '=("unencoded-digest";sf);keyid="' + k + '";tag="ed25519-integrity"'; }).join(', ')]);
    }
    if (!includeCredentials) hl.push(['Cookie', '']);
    /* (the URL's credentials, XMLHttpRequest.open's or written in it: Basic authentication, Fetch 4.6 step 14 as an entry the request already has) */
    /* (and once accepted, the origin's authentication entry: its later requests with credentials send it too, Fetch 4.6 step 14) */
    var authNew = null;
    var authCache = global.__cyberShared && typeof global.__cyberShared === 'object' ? (global.__cyberShared.httpAuth || (global.__cyberShared.httpAuth = {})) : {};
    if (includeCredentials && (url.username || url.password) && !listHas(hl, 'authorization')) {
        var dec = function (x) { try { return decodeURIComponent(x); } catch (e) { return x; } };
        var up = unescape(encodeURIComponent(dec(url.username) + ':' + dec(url.password)));
        authNew = 'Basic ' + global.btoa(up);
        hl.push(['Authorization', authNew]);
    } else if (includeCredentials && !listHas(hl, 'authorization') && Object.prototype.hasOwnProperty.call(authCache, url.origin)) hl.push(['Authorization', authCache[url.origin]]);
    /* (upgrade-insecure-requests: the request's http URL made https, CSP's "upgrade request to a potentially trustworthy URL") */
    if (url.protocol === 'http:' && global.__cyberCsp && typeof global.__cyberCsp.uir === 'function' && global.__cyberCsp.uir() &&
        !(typeof global.__cyberCsp.exempted === 'function' && global.__cyberCsp.exempted(url.href))) {
        url = new global.URL('https:' + url.href.slice(5));
        if (url.port === '80') url.port = '';
    }
    /* (Mixed Content 2: an https document's request of an http URL, this hop: blocked) */
    /* (an opaque origin's too, a data: or blob: worker's or frame's an https document made: its secure context decides) */
    var mcSecure = false;
    if (url.protocol === 'http:' && !trustworthy(url) && !(req.origin && /^https:/.test(String(req.origin)))) {
        try { mcSecure = global.isSecureContext === true && /^(https|data|blob):$/.test(String(global.location.protocol)); } catch (e) { mcSecure = false; }
    }
    if (url.protocol === 'http:' && !trustworthy(url) && ((req.origin && /^https:/.test(String(req.origin))) || mcSecure)) return syncRes(true, networkError('mixed content'));
    var lines = hl.map(function (h) { return h[0] + ': ' + h[1]; });
    var noFrag = new global.URL(url.href);
    noFrag.hash = '';
    /* (the body is read as it is sent: its stream, the page's, is used) */
    var bodyP = ctl.sync ? syncRes(true, req.body ? (req.body.bytes || null) : null) : req.body ? readAll(req.body) : P.resolve(null);
    if (ctl.sync && req.body && !req.body.bytes) return syncRes(true, networkError('a synchronous request cannot send a stream'));
    /* (fetch()'s own requests: the body as it comes (__cyberHttp's opts.stream, a cors read's), a stream the record's
     * body becomes; not with integrity metadata (it reads the body whole), nor a preflight's or a synchronous one's) */
    var st_ = null, sc_ = null, sink_ = null;
    /* (a same-origin one too: YouTube's get_watch, read as it comes, starts the next video before its page data is in) */
    if (ctl.stream && !ctl.sync && !preflight && !req.integrity && (req.tainting === 'cors' || (req.tainting === 'basic' && req.mode !== 'navigate' && req.mode !== 'no-cors'))) {
        st_ = SX.createReadableByteStream(function () { }, function () { return P.resolve(); }, function () { return P.resolve(); });
        sc_ = SX.controller(st_);
        sink_ = function (kind, data) {
            if (SX.state(st_) !== 'readable') return;
            try {
                if (kind === 0) { if (data && data.byteLength) SX.readableByteStreamControllerEnqueue(sc_, new Uint8Array(data)); }
                else if (kind === 1) SX.readableByteStreamControllerClose(sc_);
                else errorStream(st_, TE(String(data || 'network error')));
            } catch (e) { }
        };
    }
    return then(bodyP, function (bytes) {
        if (ctl.aborted) return networkError('aborted');
        if (bytes === null && (req.method === 'POST' || req.method === 'PUT')) bytes = new Uint8Array(0);
        var sent;
        if (ctl.sync) {
            try { sent = syncRes(true, cyberHttp(noFrag.href, req.method, lines, bytes, { cors: req.tainting === 'cors', frame: req.mode === 'navigate' || !!(req.fedcm && req.mode === 'no-cors'), origin: so, sync: true })); }
            catch (e) { sent = syncRes(false, e); }
        } else sent = cyberHttp(noFrag.href, req.method, lines, bytes, sink_ ? { cors: req.tainting === 'cors', frame: req.mode === 'navigate' || !!(req.fedcm && req.mode === 'no-cors'), origin: so, stream: sink_ }
                                                                         : { cors: req.tainting === 'cors', frame: req.mode === 'navigate' || !!(req.fedcm && req.mode === 'no-cors'), origin: so });
        return then(sent, function (rec) {
            var head = parseHead(rec.head);
            var resp = newResponseState();
            resp.type = 'basic';
            resp.status = rec.status;
            if (authNew && rec.status !== 401) authCache[url.origin] = authNew;
            resp.statusText = head.statusText;
            resp.headerList = head.headerList;
            if (rec.streamed && st_) {
                resp.bytes = null;
                resp.body = { stream: st_, source: null, length: null, bytes: null, used: false, error: null };
                return resp;
            }
            var body = new Uint8Array(rec.body);
            resp.bytes = body;
            resp.body = bodyFromBytes(body);
            /* (a body http_download.c could not decode: the response, its body an error when read) */
            var bad = head.headerList.findIndex(function (h) { return String(h[0]).toLowerCase() === 'x-cyber-body-error'; });
            if (bad >= 0) { head.headerList.splice(bad, 1); resp.body.error = TE('Failed to decode the response body'); }
            return resp;
        }, function (e) { return networkError(e && e.message); });
    }, function (e) { return networkError(e && e.message); });
}
function corsPreflight(req, ctl) {
    var pre = Object.assign({}, req);
    pre.method = 'OPTIONS';
    pre.urlList = req.urlList.slice();
    pre.headerList = [['Accept', '*/*'], ['Access-Control-Request-Method', req.method]];
    var names = corsUnsafeNames(req.headerList);
    if (names.length) pre.headerList.push(['Access-Control-Request-Headers', names.join(',')]);
    pre.body = null;
    pre.tainting = 'cors';
    pre.mode = 'cors';
    return then(networkFetch(pre, true, ctl), function (resp) {
        if (resp.type === 'error') return resp;
        if (!corsCheck(req, resp) || resp.status < 200 || resp.status > 299) return networkError('CORS preflight failed');
        var ms = extractTokens(resp.headerList, 'access-control-allow-methods');
        var hn = extractTokens(resp.headerList, 'access-control-allow-headers');
        if (ms === false || hn === false) return networkError('CORS preflight: bad Access-Control-Allow-*');
        if (ms === null) ms = req.useCorsPreflight ? [req.method] : [];
        if (hn === null) hn = [];
        var cred = req.credentials === 'include';
        if (ms.indexOf(req.method) < 0 && !safeMethod(req.method) && (cred || ms.indexOf('*') < 0)) return networkError('CORS preflight: method not allowed');
        var hlow = hn.map(function (x) { return x.toLowerCase(); });
        if (listHas(req.headerList, 'authorization') && hlow.indexOf('authorization') < 0) return networkError('CORS preflight: Authorization not allowed');
        for (var i = 0; i < names.length; i++)
            if (hlow.indexOf(names[i]) < 0 && (cred || hlow.indexOf('*') < 0)) return networkError('CORS preflight: header ' + names[i] + ' not allowed');
        var maxAge = 5, ma = listGet(resp.headerList, 'access-control-max-age');
        if (ma !== null && /^\d+$/.test(ma)) maxAge = Math.min(Number(ma), 7200);
        if (maxAge > 0) {
            ms.forEach(function (m) { cacheAdd(req, 'method', m, maxAge); });
            hn.forEach(function (h) { cacheAdd(req, 'header', h, maxAge); });
        }
        return resp;
    });
}
/* (Fetch "cross-origin resource policy check": a no-cors response of another origin its Cross-Origin-Resource-Policy
 * keeps to its own origin, or its site) */
function siteOf(origin) {
    var m = /^([a-z]+:)\/\/(\[[^\]]*\]|[^:\/]+)/.exec(origin);
    if (!m) return origin;
    var host = m[2];
    if (/^\[|^\d+\.\d+\.\d+\.\d+$/.test(host)) return m[1] + host;
    var parts = host.split('.');
    return m[1] + parts.slice(-2).join('.');
}
function corpBlocks(req, resp) {
    if (req.mode !== 'no-cors' || !resp || !resp.headerList) return false;
    var v = listGet(resp.headerList, 'cross-origin-resource-policy');
    if (v === null) return false;
    v = String(v).trim();
    var ro = req.origin, uo = urlOrigin(currentURL(req));
    if (typeof ro !== 'string' || sameOrigin(ro, uo)) return false;
    if (v === 'same-origin') return true;
    if (v === 'same-site') {
        /* (a secure origin's request: an insecure response not of its site) */
        if (/^https:/.test(ro) && !/^https:/.test(uo)) return true;
        return ro === 'null' || siteOf(ro) !== siteOf(uo);
    }
    return false;
}
function httpFetch(req, makePreflight, ctl) {
    var pre = res(ctl, null);
    if (makePreflight) {
        var needed = !cacheMatch(req, 'method', req.method) && !safeMethod(req.method) || req.useCorsPreflight && !cacheMatch(req, 'method', req.method);
        if (!needed) needed = corsUnsafeNames(req.headerList).some(function (n) { return !cacheMatch(req, 'header', n); });
        if (needed) pre = corsPreflight(req, ctl);
    }
    return then(pre, function (pr) {
        if (pr && pr.type === 'error') { cacheClear(req); return pr; }
        if (ctl.aborted) return networkError('aborted');
        return then(networkFetch(req, false, ctl), function (resp) {
            if (resp.type === 'error') return resp;
            if (corpBlocks(req, resp)) return networkError('blocked by Cross-Origin-Resource-Policy');
            if (req.tainting === 'cors' && !corsCheck(req, resp)) { cacheClear(req); return networkError('CORS check failed'); }
            if (redirectStatus(resp.status)) {
                if (req.redirect === 'error') return networkError('redirect mode is error');
                if (req.redirect === 'manual') {
                    var f = newResponseState();
                    f.type = 'opaqueredirect';
                    f.status = 0;
                    f.internal = resp;
                    f.urlList = req.urlList.slice();
                    return f;
                }
                return redirectFetch(req, resp, ctl);
            }
            return resp;
        });
    });
}
function redirectFetch(req, resp, ctl) {
    var loc = listGet(resp.headerList, 'location');
    if (loc === null) return resp;
    /* (the header's bytes past ASCII, percent-encoded as they are: whatwg/fetch#883, what browsers do) */
    loc = loc.replace(/[\x80-\xff]/g, function (c) { return '%' + c.charCodeAt(0).toString(16).toUpperCase(); });
    var cur = currentURL(req);
    var locURL = parseURL(loc, cur.href);
    if (!locURL) return networkError('bad Location');
    if (!locURL.hash && cur.hash) locURL.hash = cur.hash;
    if (locURL.protocol !== 'http:' && locURL.protocol !== 'https:') return networkError('redirect to a non-HTTP(S) URL');
    if (req.redirectCount === 20) return networkError('too many redirects');
    req.redirectCount++;
    if (req.mode === 'cors' && (locURL.username || locURL.password) && !sameOrigin(req.origin, urlOrigin(locURL))) return networkError('redirect with credentials');
    if (req.tainting === 'cors' && (locURL.username || locURL.password)) return networkError('redirect with credentials');
    if (resp.status !== 303 && req.body && req.body.source === null) return networkError('cannot redirect a streamed body');
    if (!sameOrigin(urlOrigin(locURL), urlOrigin(cur)) && !sameOrigin(req.origin, urlOrigin(cur))) req.taintedOrigin = true;
    if (((resp.status === 301 || resp.status === 302) && req.method === 'POST') || (resp.status === 303 && req.method !== 'GET' && req.method !== 'HEAD')) {
        req.method = 'GET';
        req.body = null;
        ['content-encoding', 'content-language', 'content-location', 'content-type'].forEach(function (n) { listDelete(req.headerList, n); });
    }
    if (!sameOrigin(urlOrigin(cur), urlOrigin(locURL))) listDelete(req.headerList, 'authorization');
    if (req.body && req.body.source !== null) {
        var ex = blobBytes(req.body.source) !== undefined || isFormData(req.body.source) ? extractBody(req.body.source, false) : { body: bodyFromBytes(req.body.bytes) };
        req.body = ex.body;
    }
    req.urlList.push(locURL);
    var rp = listGet(resp.headerList, 'referrer-policy');
    if (rp !== null) {
        var pol = '';
        decodeSplit(rp).forEach(function (t) { t = t.toLowerCase(); if (POLICIES.indexOf(t) > 0) pol = t; });
        if (pol) req.referrerPolicy = pol;
    }
    return mainFetch(req, true, ctl);
}
function schemeFetch(req, ctl) {
    var url = currentURL(req);
    var r;
    switch (url.protocol) {
    case 'about:': return res(ctl, networkError('about: URL'));
    case 'data:': {
        var d = processDataURL(url);
        if (!d) return res(ctl, networkError('bad data: URL'));
        r = newResponseState();
        r.type = 'basic';
        r.statusText = 'OK';
        r.headerList = [['Content-Type', serializeMime(d.mime)]];
        r.body = bodyFromBytes(d.body);
        return res(ctl, r);
    }
    case 'blob:': {
        var key = url.href.replace(/#.*$/, '');
        var reg = global.__blobRegistry, blob = reg ? reg[key] : undefined, by = blobBytes(blob);
        if (req.method !== 'GET' || by === undefined) return res(ctl, networkError('blob: URL'));
        r = newResponseState();
        r.type = 'basic';
        var type = blob.type, range = listGet(req.headerList, 'range');
        if (range === null) {
            r.statusText = 'OK';
            r.headerList = [['Content-Length', String(by.length)], ['Content-Type', type]];
            r.body = bodyFromBytes(by.slice());
            return res(ctl, r);
        }
        var rg = parseRange(range, true);
        if (!rg) return res(ctl, networkError('bad Range'));
        var full = by.length, start = rg[0], end = rg[1];
        if (start === null) {
            start = Math.max(0, full - end);
            end = full - 1;
        } else {
            if (start >= full) return res(ctl, networkError('Range not satisfiable'));
            if (end === null || end >= full) end = full - 1;
        }
        var part = by.slice(start, end + 1);
        r.status = 206;
        r.statusText = 'Partial Content';
        r.headerList = [['Content-Length', String(part.length)], ['Content-Type', type], ['Content-Range', 'bytes ' + start + '-' + end + '/' + full]];
        r.body = bodyFromBytes(part);
        return res(ctl, r);
    }
    case 'http:': case 'https:': return httpFetch(req, false, ctl);
    }
    return res(ctl, networkError('unknown scheme'));
}
/* (Fetch 4.1 step 7: should request be blocked by Content Security Policy? csp.js; a report's own POST is not) */
var CSP_KIND = { '': 'connect', json: 'connect', image: 'img', style: 'style', font: 'font', script: 'script', worker: 'worker',
                 sharedworker: 'worker', audio: 'media', video: 'media', track: 'media', iframe: 'frame', frame: 'frame',
                 manifest: 'manifest', object: 'object', embed: 'object', paintworklet: 'script', audioworklet: 'script',
                 animationworklet: 'script', layoutworklet: 'script' };
function cspBlocks(req, url) {
    var c = global.__cyberCsp;
    if (!c || req.destination === 'report' || c.reporting(url.href)) return false;
    /* (Connection-Allowlist: any destination) */
    if (c.calBlocks && c.calBlocks(url.href, req.redirectCount > 0)) return true;
    var kind = CSP_KIND[req.destination];
    if (!kind) return false;
    return !c.allow(kind, url.href, null, req.redirectCount > 0 ? 1 : 0, req.redirectCount > 0 && req.urlList[0] ? String(req.urlList[0].href || req.urlList[0]) : undefined);
}
function mainFetch(req, recursive, ctl) {
    var url = currentURL(req);
    /* (upgrade-insecure-requests: an http URL made https first, before its origin decides the mode; CSP / Mixed Content
     * "upgrade a request to a potentially trustworthy URL") */
    if (url.protocol === 'http:' && req.mode !== 'navigate' && global.__cyberCsp && typeof global.__cyberCsp.uir === 'function' && global.__cyberCsp.uir() &&
        !(typeof global.__cyberCsp.exempted === 'function' && global.__cyberCsp.exempted(url.href))) {
        var up = new global.URL('https:' + url.href.slice(5));
        if (up.port === '80') up.port = '';
        req.urlList[req.urlList.length - 1] = up;
        url = up;
    }
    if (req.origin === 'client') req.origin = envOrigin();
    if (req.referrerPolicy === '') req.referrerPolicy = docPolicy() || 'strict-origin-when-cross-origin';
    if (req.referrer !== 'no-referrer') req.referrer = determineReferrer(req);
    var p;
    if (badPort(url)) p = res(ctl, networkError('bad port'));
    else if (cspBlocks(req, url)) p = res(ctl, networkError('blocked by Content Security Policy'));
    else if ((sameOrigin(urlOrigin(url), req.origin) && req.tainting === 'basic') || url.protocol === 'data:' || req.mode === 'navigate' || req.mode === 'websocket') {
        req.tainting = 'basic';
        p = schemeFetch(req, ctl);
    } else if (req.mode === 'same-origin') p = res(ctl, networkError('same-origin mode, another origin'));
    else if (req.mode === 'no-cors') {
        if (req.redirect !== 'follow') p = res(ctl, networkError('no-cors with redirect mode ' + req.redirect));
        else { req.tainting = 'opaque'; p = schemeFetch(req, ctl); }
    } else if (url.protocol !== 'http:' && url.protocol !== 'https:') p = res(ctl, networkError('not HTTP(S)'));
    else {
        req.tainting = 'cors';
        var pf = req.useCorsPreflight || (req.unsafe && (!safeMethod(req.method) || corsUnsafeNames(req.headerList).length > 0));
        p = httpFetch(req, pf, ctl);
    }
    if (recursive) return p;
    return then(p, function (resp) {
        if (resp.type === 'error') return resp;
        var internal = resp.internal || resp;
        if (!internal.urlList.length) internal.urlList = req.urlList.slice();
        if (resp.type === 'basic' && !resp.internal) {
            if (req.tainting === 'cors') resp = filterCors(req, resp);
            else if (req.tainting === 'opaque' && !req.fedcm) resp = filterOpaque(resp);
            else resp = filterBasic(resp);
        }
        if (resp.type === 'opaqueredirect') resp.urlList = internal.urlList;
        if (req.method === 'HEAD' || req.method === 'CONNECT' || nullBodyStatus(internal.status)) { internal.body = null; if (resp.type === 'basic' || resp.type === 'cors') resp.body = null; }
        var ud = unencodedDigestCheck(resp);
        var after = function () {
            var sg = signatureCheck(req, resp);
            var fin = function (ok) {
                if (!ok) return networkError('integrity signature');
                return req.integrity !== '' ? integrityCheck(req, resp) : resp;
            };
            return sg ? then(sg, fin, function () { return networkError('integrity signature'); }) : fin(true);
        };
        if (ud) return then(ud, function (ok) {
            if (!ok) return networkError('Unencoded-Digest mismatch');
            return after();
        });
        return after();
    });
}
/* ---- Signature-based SRI (WICG): Ed25519 keys in the integrity metadata, RFC 9421 message signatures tagged "sri" ---- */
function sigB64(v) {
    try { var b = global.atob(String(v).replace(/-/g, '+').replace(/_/g, '/')); return b; } catch (e) { return null; }
}
function sigKeys(integrity) {
    var out = [];
    String(integrity || '').trim().split(/\s+/).forEach(function (t) {
        var m = /^ed25519-([A-Za-z0-9+/_-]+={0,2})(\?.*)?$/.exec(t);
        if (!m) return;
        var b = sigB64(m[1]);
        if (b === null || b.length !== 32) return;
        var k = global.btoa(b);
        if (out.indexOf(k) < 0) out.push(k);
    });
    return out;
}
/* (RFC 8941 structured fields: a dictionary's members, each { value, params, inner } ; null when it does not parse) */
function sfParseDict(str) {
    var i = 0, n = str.length, out = [];
    var ows = function () { while (i < n && (str[i] === ' ' || str[i] === '\t')) i++; };
    var sp = function () { while (i < n && str[i] === ' ') i++; };
    var key = function () {
        var m = /^[a-z*][a-z0-9_\-.*]*/.exec(str.slice(i));
        if (!m) throw 0;
        i += m[0].length;
        return m[0];
    };
    var bare = function () {
        var c = str[i];
        if (c === '"') {
            var o = '';
            i++;
            for (;;) {
                if (i >= n) throw 0;
                var ch = str[i++];
                if (ch === '\\') { if (i >= n) throw 0; var e = str[i++]; if (e !== '"' && e !== '\\') throw 0; o += e; }
                else if (ch === '"') return { t: 's', v: o };
                else { var cc = ch.charCodeAt(0); if (cc < 0x20 || cc > 0x7e) throw 0; o += ch; }
            }
        }
        if (c === ':') {
            var j = str.indexOf(':', i + 1);
            if (j < 0) throw 0;
            var b = str.slice(i + 1, j);
            if (!/^[A-Za-z0-9+/=]*$/.test(b)) throw 0;
            i = j + 1;
            return { t: 'b', v: b };
        }
        if (c === '?') { var bv = str[i + 1]; if (bv !== '0' && bv !== '1') throw 0; i += 2; return { t: 'q', v: bv === '1' }; }
        var mn = /^-?\d+(\.\d+)?/.exec(str.slice(i));
        if (mn) { i += mn[0].length; return { t: mn[1] ? 'd' : 'i', v: mn[0] }; }
        var mt = /^[A-Za-z*][!#$%&'*+\-.^_`|~0-9A-Za-z:\/]*/.exec(str.slice(i));
        if (mt) { i += mt[0].length; return { t: 't', v: mt[0] }; }
        throw 0;
    };
    var params = function () {
        var ps = [];
        while (i < n && str[i] === ';') {
            i++;
            sp();
            var k = key(), v = { t: 'q', v: true };
            if (str[i] === '=') { i++; v = bare(); }
            ps = ps.filter(function (p) { return p[0] !== k; });
            ps.push([k, v]);
        }
        return ps;
    };
    var item = function () { var v = bare(); return { value: v, params: params() }; };
    try {
        ows();
        while (i < n) {
            var k = key(), mem;
            if (str[i] === '=') {
                i++;
                if (str[i] === '(') {
                    i++;
                    var inner = [];
                    for (;;) {
                        sp();
                        if (str[i] === ')') { i++; break; }
                        inner.push(item());
                        if (str[i] !== ' ' && str[i] !== ')') throw 0;
                    }
                    mem = { inner: inner, params: params() };
                } else mem = item();
            } else mem = { value: { t: 'q', v: true }, params: params() };
            out = out.filter(function (m) { return m.key !== k; });
            mem.key = k;
            out.push(mem);
            ows();
            if (i >= n) break;
            if (str[i] !== ',') throw 0;
            i++;
            ows();
            if (i >= n) throw 0;
        }
    } catch (e) { return null; }
    return out;
}
function sfBare(v) {
    if (v.t === 's') return '"' + v.v.replace(/\\/g, '\\\\').replace(/"/g, '\\"') + '"';
    if (v.t === 'b') return ':' + v.v + ':';
    if (v.t === 'q') return v.v ? '?1' : '?0';
    return v.v;
}
function sfParams(ps) { return ps.map(function (p) { return ';' + p[0] + (p[1].t === 'q' && p[1].v ? '' : '=' + sfBare(p[1])); }).join(''); }
function sfItem(it) { return sfBare(it.value) + sfParams(it.params); }
function sfMember(m) {
    if (m.inner) return '(' + m.inner.map(sfItem).join(' ') + ')' + sfParams(m.params);
    return sfItem(m);
}
function sfParam(ps, k) { for (var j = 0; j < ps.length; j++) if (ps[j][0] === k) return ps[j][1]; return undefined; }
function signatureCheck(req, resp) {
    var internal = resp.internal || resp;
    var hl = internal.headerList || [];
    var hget = function (name) {
        var v = hl.filter(function (h) { return String(h[0]).toLowerCase() === name; }).map(function (h) { return String(h[1]).trim(); });
        return v.length ? v.join(', ') : null;
    };
    var keys = sigKeys(req.integrity);
    var si = hget('signature-input');
    if (!si) return keys.length ? Promise.resolve(false) : null;
    var inputs = sfParseDict(si);
    if (!inputs) return keys.length ? Promise.resolve(false) : null;
    inputs = inputs.filter(function (m) { var t = sfParam(m.params, 'tag'); return m.inner && t && t.t === 's' && t.v === 'sri'; });
    if (!inputs.length) return keys.length ? Promise.resolve(false) : null;
    if (!global.crypto || !global.crypto.subtle) return Promise.resolve(false);
    var sigs = sfParseDict(hget('signature') || '') || [];
    var url = currentURL(req);
    var jobs = inputs.map(function (m) {
        var kid = sfParam(m.params, 'keyid'), sig = sigs.filter(function (x) { return x.key === m.key; })[0];
        if (!kid || kid.t !== 's' || !sig || !sig.value || sig.value.t !== 'b') return null;
        var kb = sigB64(kid.v), sb = sigB64(sig.value.v);
        if (kb === null || kb.length !== 32 || sb === null || sb.length !== 64) return null;
        var alg = sfParam(m.params, 'alg');
        if (alg && !(alg.t === 's' && alg.v === 'ed25519')) return null;
        var lines = [], seen = {}, hasDigest = false;
        for (var j = 0; j < m.inner.length; j++) {
            var c = m.inner[j];
            if (c.value.t !== 's') return null;
            var name = c.value.v, id = sfItem(c);
            if (seen[id]) return null;
            seen[id] = 1;
            var isReq = sfParam(c.params, 'req') !== undefined, v;
            if (name.charAt(0) === '@') {
                if (name === '@status') { if (isReq) return null; v = String(internal.status); }
                else {
                    if (!isReq) return null;
                    if (name === '@path') v = url.pathname || '/';
                    else if (name === '@query') v = url.search || '?';
                    else if (name === '@authority') v = url.host.toLowerCase();
                    else if (name === '@scheme') v = url.protocol.replace(/:$/, '').toLowerCase();
                    else if (name === '@method') v = req.method;
                    else if (name === '@target-uri') v = url.href;
                    else return null;
                }
            } else {
                if (name !== name.toLowerCase() || isReq) return null;
                v = hget(name);
                if (v === null) return null;
                if (sfParam(c.params, 'sf') !== undefined) {
                    var d = sfParseDict(v);
                    if (!d) return null;
                    v = d.map(function (x) { return x.key + (x.value && x.value.t === 'q' && x.value.v && !x.inner ? sfParams(x.params) : '=' + sfMember(x)); }).join(', ');
                    if (name === 'unencoded-digest') hasDigest = true;
                }
            }
            lines.push(id + ': ' + v);
        }
        if (!hasDigest) return null;
        lines.push('"@signature-params": ' + sfMember(m));
        var base = lines.join('\n');
        var bytes = function (b) { var u = new Uint8Array(b.length); for (var q = 0; q < b.length; q++) u[q] = b.charCodeAt(q); return u; };
        return then(global.crypto.subtle.importKey('raw', bytes(kb), { name: 'Ed25519' }, false, ['verify']), function (key) {
            return then(global.crypto.subtle.verify({ name: 'Ed25519' }, key, bytes(sb), new global.TextEncoder().encode(base)), function (ok) {
                return ok ? global.btoa(kb) : null;
            });
        }, function () { return null; });
    });
    if (jobs.some(function (j) { return j === null; })) return Promise.resolve(false);
    return then(Promise.all(jobs), function (rs) {
        if (rs.some(function (r) { return r === null; })) return false;
        return !keys.length || rs.some(function (k) { return keys.indexOf(k) >= 0; });
    }, function () { return false; });
}
/* (Unencoded-Digest, a structured dictionary of sha-256 / sha-512 byte sequences: each one the body must match, else a
 * network error; null without one) */
function unencodedDigestCheck(resp) {
    var internal = resp.internal || resp;
    var vals = (internal.headerList || []).filter(function (h) { return String(h[0]).toLowerCase() === 'unencoded-digest'; })
        .map(function (h) { return String(h[1]); });
    if (!vals.length) return null;
    var want = [];
    vals.join(',').split(',').forEach(function (m) {
        var e = /^\s*([a-z*][a-z0-9_.*-]*)\s*=\s*:([A-Za-z0-9+/=]*):\s*(;.*)?$/.exec(m);
        if (e && (e[1] === 'sha-256' || e[1] === 'sha-512')) want.push({ alg: e[1] === 'sha-256' ? 'SHA-256' : 'SHA-512', value: e[2] });
    });
    if (!want.length || !internal.body || !global.crypto || !global.crypto.subtle) return null;
    return then(readAll(internal.body), function (bytes) {
        var nb = bodyFromBytes(bytes);
        internal.body = nb;
        if (resp !== internal) resp.body = nb;
        var algs = {};
        want.forEach(function (w) { algs[w.alg] = 1; });
        var names = Object.keys(algs);
        return then(Promise.all(names.map(function (a) { return global.crypto.subtle.digest(a, bytes); })), function (ds) {
            var got = {};
            names.forEach(function (a, i) {
                var b = new Uint8Array(ds[i]), str = '';
                for (var k = 0; k < b.length; k++) str += String.fromCharCode(b[k]);
                got[a] = global.btoa(str).replace(/=+$/, '');
            });
            return want.every(function (w) { return got[w.alg] === w.value.replace(/=+$/, ''); });
        });
    }, function () { return false; });
}
function filterBasic(r) {
    var f = Object.assign({}, r);
    f.type = 'basic';
    f.internal = r;
    f.headerList = r.headerList.filter(function (h) { return !forbiddenResponseHeader(h[0]); });
    return f;
}
function filterCors(req, r) {
    var exposed = [];
    var names = extractTokens(r.headerList, 'access-control-expose-headers');
    if (names && names.length) {
        if (req.credentials !== 'include' && names.indexOf('*') >= 0) exposed = r.headerList.map(function (h) { return h[0].toLowerCase(); });
        else exposed = names.map(function (n) { return n.toLowerCase(); });
    }
    var f = Object.assign({}, r);
    f.type = 'cors';
    f.internal = r;
    f.headerList = r.headerList.filter(function (h) {
        var n = h[0].toLowerCase();
        return !forbiddenResponseHeader(n) && (SAFE_RESPONSE.indexOf(n) >= 0 || exposed.indexOf(n) >= 0);
    });
    return f;
}
function filterOpaque(r) {
    var f = newResponseState();
    f.type = 'opaque';
    f.status = 0;
    f.internal = r;
    return f;
}
/* (Subresource Integrity: sha256/384/512 of the body against the strongest listed) */
function integrityCheck(req, resp) {
    var meta = req.integrity.trim().split(/\s+/).map(function (t) {
        var m = /^(sha256|sha384|sha512)-([A-Za-z0-9+/=_-]+)(\?.*)?$/.exec(t);
        return m ? { alg: m[1], value: m[2].replace(/-/g, '+').replace(/_/g, '/') } : null;
    }).filter(Boolean);
    if (resp.type === 'opaque' || resp.type === 'opaqueredirect') return networkError('integrity: opaque response');
    if (!meta.length) return resp;
    var rank = { sha256: 1, sha384: 2, sha512: 3 }, best = 0;
    meta.forEach(function (m) { if (rank[m.alg] > best) best = rank[m.alg]; });
    meta = meta.filter(function (m) { return rank[m.alg] === best; });
    var internal = resp.internal || resp;
    return then(readAll(internal.body), function (bytes) {
        var alg = { 1: 'SHA-256', 2: 'SHA-384', 3: 'SHA-512' }[best];
        return then(global.crypto.subtle.digest(alg, bytes), function (d) {
            var b = new Uint8Array(d), s = '';
            for (var i = 0; i < b.length; i++) s += String.fromCharCode(b[i]);
            var got = global.btoa(s);
            var norm = function (v) { return v.replace(/=+$/, ''); };
            if (!meta.some(function (m) { return norm(m.value) === norm(got); })) return networkError('integrity mismatch');
            var nb = bodyFromBytes(bytes);
            internal.body = nb;
            if (resp !== internal) resp.body = nb;
            return resp;
        });
    }, function () { return networkError('integrity: body'); });
}
var DEST_SYM = Symbol.for('cyber.destination');
/* (Resource Timing: a fetch's or an XMLHttpRequest's entry, into the engine's log, __cyberResourceAdd in layout_api.c) */
function rtLog(url, t0, resp, initiator) {
    var add = global.__cyberResourceAdd;
    if (typeof add !== 'function' || !url) return;
    try {
        var inner = resp && (resp.internal || resp);
        var err = !resp || resp.type === 'error';
        var status = err || resp.type === 'opaque' || resp.type === 'opaqueredirect' ? 0 : inner.status || 0;
        var mime = '', tao = !err && resp.type === 'basic', enc = null;
        (inner && inner.headerList || []).forEach(function (h) {
            var n = String(h[0]).toLowerCase();
            if (n === 'content-type' && !mime) mime = String(h[1]).split(';')[0].trim().toLowerCase();
            if (n === 'content-encoding') enc = enc === null ? String(h[1]) : enc + ',' + String(h[1]);
            if (n === 'timing-allow-origin' && (/\*/.test(h[1]) || String(h[1]).indexOf(global.location ? global.location.origin : '') >= 0)) tao = true;
        });
        add(String(url), t0, Date.now(), status, err || !inner.bytes ? 0 : inner.bytes.length, mime, initiator, tao);
        if (typeof global.__cyberNoteEncoding === 'function') global.__cyberNoteEncoding(String(url), enc);
    } catch (e) { }
}
function fetch(input, init) {
    var p = newPromise();
    var rtStart = Date.now();
    var reqObj;
    try { reqObj = new Request(input, init); } catch (e) { return P.reject(e); }
    if (typeof global.__cyberNoteInitiator === 'function') { try { global.__cyberNoteInitiator(reqObj.url); } catch (e) { } }
    var req = RQ.get(reqObj), signal = SIG.get(reqObj);
    var ctl = { aborted: false, stream: true };
    var respObj = null;
    var abortFetch = function (error) {
        p.reject(error);
        if (req.body && req.body.stream && SX.state(req.body.stream) === 'readable') SX.readableStreamCancel(req.body.stream, error);
        if (respObj) { var s = RS.get(respObj); abortBody(s.body, error); }
    };
    if (signal.aborted) { abortFetch(signal.reason); return p.promise; }
    var done = false;
    var onAbort = function () {
        if (done && !respObj) return;
        ctl.aborted = true;
        abortFetch(signal.reason);
    };
    if (global.__cyberAbortAdd) global.__cyberAbortAdd(signal, onAbort);
    else signal.addEventListener('abort', onAbort);
    var work = cloneRequestStateShallow(req);
    /* (the engine's own fetches of a destination, a worklet's module: Symbol.for('cyber.destination') in init) */
    if (init && typeof init === 'object' && typeof init[DEST_SYM] === 'string') work.destination = init[DEST_SYM];
    /* (FedCM's own requests, idl_apis3_impl.js: their Sec-Fetch-Site and Origin as FedCM sets them, a no-cors body readable) */
    if (init && typeof init === 'object' && init[Symbol.for('cyber.fedcm')]) work.fedcm = init[Symbol.for('cyber.fedcm')];
    /* (a navigation preload request, sw.js: the navigation's own mode, destination, origin and referrer) */
    var navPre = init && typeof init === 'object' ? init[Symbol.for('cyber.navpreload')] : null;
    if (navPre) {
        work.mode = 'navigate';
        work.destination = navPre.destination || 'document';
        if (navPre.origin) work.origin = navPre.origin;
        work.referrer = navPre.referrer && typeof navPre.referrer === 'object' ? navPre.referrer : 'no-referrer';
        if (navPre.referrerPolicy) work.referrerPolicy = navPre.referrerPolicy;
    } else if (global.ServiceWorkerGlobalScope && global instanceof global.ServiceWorkerGlobalScope && /^(document|iframe|frame|embed|object)$/.test(work.destination || '')) {
        /* (a service worker's fetch of a navigation's request: no destination of its own) */
        work.destination = '';
    }
    var go = function () {
        then(mainFetch(work, false, ctl), function (resp) {
            rtLog(req.urlList[0] && req.urlList[0].href, rtStart, resp, 'fetch');
            if (ctl.aborted) return;
            if (resp.type === 'error') { done = true; p.reject(TE('Failed to fetch')); return; }
            respObj = makeResponseObject(resp, 'immutable');
            done = true;
            p.resolve(respObj);
        }, function (e) { if (!ctl.aborted) p.reject(e instanceof Error ? e : TE('Failed to fetch')); });
    };
    /* (a controlled window's request: its service worker's fetch event first, sw.js) */
    /* (main fetch's same-origin mode check comes before the service worker sees the request) */
    var soBlocked = false;
    try { soBlocked = work.mode === 'same-origin' && !sameOrigin(urlOrigin(work.urlList[0]), work.origin === 'client' ? envOrigin() : work.origin); } catch (e) { }
    var swp = !soBlocked && typeof global.__cyberSwFetch === 'function' && !(init && typeof init === 'object' && init[DEST_SYM]) ? global.__cyberSwFetch(reqObj) : null;
    if (swp) {
        then(swp, function (r) {
            if (ctl.aborted) return;
            /* (HTTP fetch: a service worker's cors response to a same-origin request, an opaque one to a non-no-cors one, a network error) */
            if (r && r.res && ((r.res.type === 'cors' && work.mode === 'same-origin') || (r.res.type === 'opaque' && work.mode !== 'no-cors') ||
                (r.res.type === 'opaqueredirect' && work.redirect !== 'manual') || (work.redirect !== 'follow' && r.res.urlList && r.res.urlList.length > 1))) { done = true; p.reject(TE('Failed to fetch')); return; }
            if (r && r.res) {
                var st = Object.assign({}, r.res);
                st.urlList = (r.res.urlList || []).slice();
                st.headerList = (r.res.headerList || []).map(function (h) { return h.slice(); });
                st.body = r.res.cachedBytes ? bodyFromBytes(new Uint8Array(r.res.cachedBytes)) : null;
                delete st.cachedBytes;
                respObj = makeResponseObject(st, 'immutable');
                done = true;
                p.resolve(respObj);
            } else if (r && r.error) { done = true; p.reject(TE('Failed to fetch')); }
            else go();
        }, function () { go(); });
        return p.promise;
    }
    go();
    return p.promise;
}
/* (fetch works on the request itself, as the spec's: its body is the Request object's, now in use) */
function cloneRequestStateShallow(r) {
    var c = Object.assign({}, r);
    c.urlList = r.urlList.slice();
    c.headerList = r.headerList.map(function (h) { return h.slice(); });
    return c;
}
setFnName(fetch, 'fetch', 1);
Object.defineProperty(global, 'fetch', { value: fetch, writable: true, enumerable: true, configurable: true });

/* ================================================================ XMLHttpRequest (https://xhr.spec.whatwg.org/) */
(function () {
var ET = global.EventTarget;
if (typeof ET !== 'function') return;
var XS = new WeakMap(), UP = new WeakMap();
/* (the event classes as they are now: a page may delete or replace the globals) */
var XEv = global.Event, XPE = global.ProgressEvent;
var dispatchT = global.__cyberDispatchTrusted;
function fireEv(target, ev) { if (dispatchT) dispatchT(target, ev); else target.dispatchEvent(ev); }
function progress(target, type, loaded, total) {
    var PE = XPE;
    var ev = typeof PE === 'function' ? new PE(type, { loaded: loaded, total: total, lengthComputable: total !== 0 }) : new XEv(type);
    fireEv(target, ev);
}
function handlerAttrs(proto, names) {
    names.forEach(function (n) {
        var key = Symbol(n);
        Object.defineProperty(proto, 'on' + n, { enumerable: true, configurable: true,
            get: Object.defineProperty(function () { if (!XS.has(this) && !UP.has(this)) throw TE('Illegal invocation'); var h = this[key]; return h === undefined ? null : h; }, 'name', { value: 'get on' + n }),
            set: Object.defineProperty(function (v) {
                if (!XS.has(this) && !UP.has(this)) throw TE('Illegal invocation');
                Object.defineProperty(this, key, { value: typeof v === 'function' || isObject(v) ? v : null, writable: true, configurable: true });
                if (UP.has(this) && v) UP.get(this).listened = true;
            }, 'name', { value: 'set on' + n }) });
    });
}
function XMLHttpRequestEventTarget() { throw TE("Failed to construct 'XMLHttpRequestEventTarget': Illegal constructor"); }
XMLHttpRequestEventTarget.prototype = Object.create(ET.prototype, { constructor: { value: XMLHttpRequestEventTarget, writable: true, configurable: true } });
Object.setPrototypeOf(XMLHttpRequestEventTarget, ET);
handlerAttrs(XMLHttpRequestEventTarget.prototype, ['loadstart', 'progress', 'abort', 'error', 'load', 'timeout', 'loadend']);
function XMLHttpRequestUpload() { throw TE("Failed to construct 'XMLHttpRequestUpload': Illegal constructor"); }
XMLHttpRequestUpload.prototype = Object.create(XMLHttpRequestEventTarget.prototype, { constructor: { value: XMLHttpRequestUpload, writable: true, configurable: true } });
Object.setPrototypeOf(XMLHttpRequestUpload, XMLHttpRequestEventTarget);
var etAdd = ET.prototype.addEventListener;
function XMLHttpRequest() {
    if (!new.target) throw TE("Failed to construct 'XMLHttpRequest': Please use the 'new' operator, this DOM object constructor cannot be called as a function.");
    var x = Reflect.construct(ET, [], new.target);
    var up = Reflect.construct(ET, [], XMLHttpRequestUpload);
    /* (a listener on the upload object: the request is one that needs a preflight) */
    Object.defineProperty(up, 'addEventListener', { value: function addEventListener() { UP.get(up).listened = true; return etAdd.apply(this, arguments); }, writable: true, configurable: true });
    UP.set(up, { listened: false });
    XS.set(x, { state: 'unsent', send: false, timeout: 0, withCredentials: false, upload: up, method: 'GET', url: null, sync: false,
                headers: [], body: null, uploadComplete: false, uploadListener: false, timedOut: false, response: null, bytes: null,
                responseType: '', responseObject: undefined, overrideMime: null, ctl: null, timer: 0, gen: 0 });
    return x;
}
XMLHttpRequest.prototype = Object.create(XMLHttpRequestEventTarget.prototype, { constructor: { value: XMLHttpRequest, writable: true, configurable: true } });
Object.setPrototypeOf(XMLHttpRequest, XMLHttpRequestEventTarget);
handlerAttrs(XMLHttpRequest.prototype, ['readystatechange']);
function xs(o) { var s = XS.get(o); if (!s) throw TE('Illegal invocation'); return s; }
var STATES = { unsent: 0, opened: 1, headers: 2, loading: 3, done: 4 };
['UNSENT', 'OPENED', 'HEADERS_RECEIVED', 'LOADING', 'DONE'].forEach(function (k, i) {
    Object.defineProperty(XMLHttpRequest, k, { value: i, enumerable: true });
    Object.defineProperty(XMLHttpRequest.prototype, k, { value: i, enumerable: true });
});
function readyStateChange(x) { fireEv(x, new XEv('readystatechange')); }
function isWindow() { return !!global.document; }
function terminate(s) { if (s.ctl) s.ctl.aborted = true; s.ctl = null; if (s.timer) { global.clearTimeout(s.timer); s.timer = 0; } }
function requestError(x, s, event, exception) {
    s.state = 'done';
    s.send = false;
    s.response = networkError(event);
    s.bytes = null;
    if (s.sync) throw exception;
    readyStateChange(x);
    if (!s.uploadComplete) {
        s.uploadComplete = true;
        if (s.uploadListener) { progress(s.upload, event, 0, 0); progress(s.upload, 'loadend', 0, 0); }
    }
    progress(x, event, 0, 0);
    progress(x, 'loadend', 0, 0);
}
function finalMime(s) {
    if (s.overrideMime) return s.overrideMime;
    var m = s.response && s.response.type !== 'error' ? extractMime(s.response.headerList) : null;
    return m || parseMime('text/xml');
}
function finalCharset(s) {
    var o = s.overrideMime && s.overrideMime.params.get('charset');
    if (o) return o;
    var m = s.response && s.response.type !== 'error' ? extractMime(s.response.headerList) : null;
    return m && m.params.has('charset') ? m.params.get('charset') : null;
}
function isXmlMime(m) { var e = essence(m); return e === 'text/xml' || e === 'application/xml' || /\+xml$/.test(m.subtype); }
function decodeText(bytes, label) {
    /* (Encoding 'decode': a BOM decides, and goes) */
    if (bytes && bytes.length >= 2) {
        var bl = bytes.length >= 3 && bytes[0] === 0xEF && bytes[1] === 0xBB && bytes[2] === 0xBF ? 'utf-8' : bytes[0] === 0xFE && bytes[1] === 0xFF ? 'utf-16be' : bytes[0] === 0xFF && bytes[1] === 0xFE ? 'utf-16le' : null;
        if (bl) return new global.TextDecoder(bl).decode(bytes);
    }
    /* (a label of the replacement encoding: TextDecoder has none, its decoder gives one U+FFFD for any input) */
    if (label && /^(csiso2022kr|hz-gb-2312|iso-2022-cn|iso-2022-cn-ext|iso-2022-kr|replacement)$/i.test(String(label).trim()))
        return bytes && bytes.length ? '�' : '';
    var d;
    try { d = new global.TextDecoder(label || 'utf-8'); } catch (e) { d = new global.TextDecoder('utf-8'); }
    return d.decode(bytes);
}
function xmlEncoding(bytes) {
    var head = latin1(bytes.subarray(0, Math.min(bytes.length, 1024)));
    var m = /^<\?xml[^>]*?encoding\s*=\s*["']([A-Za-z0-9._-]+)["']/.exec(head);
    return m ? m[1] : null;
}
function textResponse(s) {
    var b = s.bytes;
    if (!b || !b.length) return '';
    var cs = finalCharset(s);
    if (s.responseType === '' && cs === null && isXmlMime(finalMime(s))) cs = xmlEncoding(b);
    return decodeText(b, cs || 'utf-8');
}
function docResponse(x, s) {
    if (!s.bytes || !s.response || s.response.type === 'error') return null;
    var m = finalMime(s), e = essence(m), doc;
    if (e === 'text/html') {
        if (s.responseType === '') return null;
        var cs = finalCharset(s);
        if (!cs) {
            var pre = latin1(s.bytes.subarray(0, Math.min(s.bytes.length, 1024)));
            var mm = /<meta[^>]+charset\s*=\s*["']?([A-Za-z0-9._-]+)/i.exec(pre);
            if (mm) cs = mm[1];
        }
        doc = (global.__cyberParseDoc || function (s_, t_) { return new global.DOMParser().parseFromString(s_, t_); })(decodeText(s.bytes, cs || 'utf-8'), 'text/html');
    } else if (isXmlMime(m)) {
        var t = textResponse(s);
        doc = (global.__cyberParseDoc || function (s_, t_) { return new global.DOMParser().parseFromString(s_, t_); })(t, 'application/xml');
        if (doc && doc.documentElement && doc.documentElement.localName === 'parsererror') return null;
    } else return null;
    try { Object.defineProperty(doc, '__cyber_url', { value: respURL(s.response), configurable: true }); } catch (e) { }
    return doc;
}
function headerListOf(s) { return s.response && s.response.type !== 'error' ? s.response.headerList : []; }
function processResponse(x, s, resp, gen) {
    if (gen !== s.gen) return;
    if (resp.type === 'error') {
        if (s.timedOut) return requestError(x, s, 'timeout', new global.DOMException('The request timed out.', 'TimeoutError'));
        return requestError(x, s, 'error', new global.DOMException('A network error occurred.', 'NetworkError'));
    }
    s.response = resp;
    var internal = resp.internal || resp;
    s.bytes = internal.bytes || (internal.body && internal.body.bytes) || new Uint8Array(0);
    if (!resp.body && resp.type !== 'opaque') s.bytes = new Uint8Array(0);
    if (!s.sync) {
        s.state = 'headers';
        readyStateChange(x);
        if (s.state !== 'headers' || gen !== s.gen) return;
        if (s.bytes.length) {
            s.state = 'loading';
            readyStateChange(x);
            if (s.state !== 'loading' || gen !== s.gen) return;
        }
        var len = s.bytes.length;
        progress(x, 'progress', len, len);
        if (gen !== s.gen) return;
    }
    s.state = 'done';
    s.send = false;
    if (s.timer) { global.clearTimeout(s.timer); s.timer = 0; }
    readyStateChange(x);
    if (gen !== s.gen) return;
    var total = s.bytes.length;
    progress(x, 'load', total, total);
    progress(x, 'loadend', total, total);
}
var XP = XMLHttpRequest.prototype;
getters(XP, {
    readyState: function () { return STATES[xs(this).state]; },
    upload: function () { return xs(this).upload; },
    responseURL: function () { var s = xs(this); return s.response && s.response.type !== 'error' ? respURL(s.response) : ''; },
    status: function () { var s = xs(this); return s.response && s.response.type !== 'error' ? s.response.status : 0; },
    statusText: function () { var s = xs(this); return s.response && s.response.type !== 'error' ? s.response.statusText : ''; },
    responseText: function () {
        var s = xs(this);
        if (s.responseType !== '' && s.responseType !== 'text') throw new global.DOMException("Failed to read the 'responseText' property from 'XMLHttpRequest': The value is only accessible if the object's 'responseType' is '' or 'text'.", 'InvalidStateError');
        if (s.state !== 'loading' && s.state !== 'done') return '';
        return textResponse(s);
    },
    response: function () {
        var s = xs(this);
        if (s.responseType === '' || s.responseType === 'text') {
            if (s.state !== 'loading' && s.state !== 'done') return '';
            return textResponse(s);
        }
        if (s.state !== 'done') return null;
        if (s.responseObject !== undefined) return s.responseObject;
        var b = s.bytes || new Uint8Array(0), out = null;
        switch (s.responseType) {
        case 'arraybuffer': out = b.slice().buffer; break;
        case 'blob': { var t = serializeMime(finalMime(s)); out = global.__cyberMakeBlob ? global.__cyberMakeBlob(b, t) : new global.Blob([b], { type: t }); break; }
        case 'document': out = docResponse(this, s); break;
        case 'json': if (b.length) { try { out = JSON.parse(utf8Decode(b)); } catch (e) { out = null; } } break;
        }
        s.responseObject = out;
        return out;
    },
    responseXML: function () {
        var s = xs(this);
        if (s.responseType !== '' && s.responseType !== 'document') throw new global.DOMException("Failed to read the 'responseXML' property from 'XMLHttpRequest': The value is only accessible if the object's 'responseType' is '' or 'document'.", 'InvalidStateError');
        if (s.state !== 'done') return null;
        if (s.responseObject !== undefined) return s.responseObject;
        return (s.responseObject = docResponse(this, s));
    }
});
Object.defineProperty(XP, 'timeout', { enumerable: true, configurable: true,
    get: Object.defineProperty(function () { return xs(this).timeout; }, 'name', { value: 'get timeout' }),
    set: Object.defineProperty(function (v) {
        var s = xs(this);
        var n = Number(v); n = isFinite(n) ? Math.trunc(n) >>> 0 : 0;
        if (isWindow() && s.sync) throw new global.DOMException("Failed to set the 'timeout' property on 'XMLHttpRequest': Timeouts cannot be set for synchronous requests made from a document.", 'InvalidAccessError');
        s.timeout = n;
    }, 'name', { value: 'set timeout' }) });
Object.defineProperty(XP, 'withCredentials', { enumerable: true, configurable: true,
    get: Object.defineProperty(function () { return xs(this).withCredentials; }, 'name', { value: 'get withCredentials' }),
    set: Object.defineProperty(function (v) {
        var s = xs(this);
        if ((s.state !== 'unsent' && s.state !== 'opened') || s.send) throw new global.DOMException("Failed to set the 'withCredentials' property on 'XMLHttpRequest': The value may only be set if the object's state is UNSENT or OPENED.", 'InvalidStateError');
        s.withCredentials = !!v;
    }, 'name', { value: 'set withCredentials' }) });
Object.defineProperty(XP, 'responseType', { enumerable: true, configurable: true,
    get: Object.defineProperty(function () { return xs(this).responseType; }, 'name', { value: 'get responseType' }),
    set: Object.defineProperty(function (v) {
        var s = xs(this);
        v = String(v);
        if (['', 'arraybuffer', 'blob', 'document', 'json', 'text'].indexOf(v) < 0) return;
        if (!isWindow() && v === 'document') return;
        if (s.state === 'loading' || s.state === 'done') throw new global.DOMException("Failed to set the 'responseType' property on 'XMLHttpRequest': The response type cannot be set if the object's state is LOADING or DONE.", 'InvalidStateError');
        if (isWindow() && s.sync) throw new global.DOMException("Failed to set the 'responseType' property on 'XMLHttpRequest': The response type cannot be changed for synchronous requests made from a document.", 'InvalidAccessError');
        s.responseType = v;
    }, 'name', { value: 'set responseType' }) });
/* (responseXML: [Exposed=Window] only) */
if (!isWindow()) { try { delete XP.responseXML; } catch (e) { } }
function needX(args, n, what) { if (args.length < n) throw TE("Failed to execute '" + what + "' on 'XMLHttpRequest': " + n + ' argument' + (n > 1 ? 's' : '') + ' required, but only ' + args.length + ' present.'); }
methods(XP, {
    open: [function (method, url, async, username, password) {
        var s = xs(this);
        needX(arguments, 2, 'open');
        method = byteString(method);
        url = usv(url);
        if (!TOKEN.test(method)) throw new global.DOMException("Failed to execute 'open' on 'XMLHttpRequest': '" + method + "' is not a valid HTTP method.", 'SyntaxError');
        if (forbiddenMethod(method)) throw new global.DOMException("Failed to execute 'open' on 'XMLHttpRequest': '" + method + "' HTTP method is unsupported.", 'SecurityError');
        method = normalizeMethod(method);
        var parsed = parseURL(url, envURL());
        if (!parsed) throw new global.DOMException("Failed to execute 'open' on 'XMLHttpRequest': Invalid URL", 'SyntaxError');
        if (arguments.length < 3) async = true;
        else async = !!async;
        if (arguments.length >= 4 && parsed.host !== '') {
            if (username !== undefined && username !== null) parsed.username = String(username);
            if (arguments.length >= 5 && password !== undefined && password !== null) parsed.password = String(password);
        }
        if (!async && isWindow() && (s.timeout !== 0 || s.responseType !== '')) throw new global.DOMException("Failed to execute 'open' on 'XMLHttpRequest': Synchronous requests from a document must not set a timeout or a response type.", 'InvalidAccessError');
        terminate(s);
        s.gen++;
        s.send = false;
        s.uploadListener = false;
        s.method = method;
        s.url = parsed;
        s.sync = !async;
        s.headers = [];
        s.response = null;
        s.bytes = null;
        s.responseObject = undefined;
        s.overrideMime = null;
        if (s.state !== 'opened') { s.state = 'opened'; readyStateChange(this); }
    }, 2],
    setRequestHeader: [function (name, value) {
        var s = xs(this);
        needX(arguments, 2, 'setRequestHeader');
        name = byteString(name); value = normalizeValue(byteString(value));
        if (s.state !== 'opened' || s.send) throw new global.DOMException("Failed to execute 'setRequestHeader' on 'XMLHttpRequest': The object's state must be OPENED.", 'InvalidStateError');
        if (!isHeaderName(name)) throw new global.DOMException("Failed to execute 'setRequestHeader' on 'XMLHttpRequest': '" + name + "' is not a valid HTTP header field name.", 'SyntaxError');
        if (!isHeaderValue(value)) throw new global.DOMException("Failed to execute 'setRequestHeader' on 'XMLHttpRequest': '" + value + "' is not a valid HTTP header field value.", 'SyntaxError');
        if (forbiddenRequestHeader(name, value)) return;
        var l = name.toLowerCase();
        for (var i = 0; i < s.headers.length; i++) if (s.headers[i][0].toLowerCase() === l) { s.headers[i][1] += ', ' + value; return; }
        s.headers.push([name, value]);
    }, 2],
    send: [function (body) {
        var s = xs(this), x = this;
        if (s.state !== 'opened') throw new global.DOMException("Failed to execute 'send' on 'XMLHttpRequest': The object's state must be OPENED.", 'InvalidStateError');
        if (s.send) throw new global.DOMException("Failed to execute 'send' on 'XMLHttpRequest': The object's state must be OPENED.", 'InvalidStateError');
        if (s.method === 'GET' || s.method === 'HEAD') body = null;
        var extracted = null, isDoc = false, isStr = false;
        if (body !== undefined && body !== null) {
            if (global.Document && body instanceof global.Document) {
                isDoc = true;
                var html = global.HTMLDocument ? body instanceof global.HTMLDocument : body.contentType === 'text/html';
                var text = html ? (body.documentElement ? body.documentElement.outerHTML : '') : new global.XMLSerializer().serializeToString(body);
                extracted = { body: bodyFromBytes(utf8(text)), type: html ? 'text/html;charset=UTF-8' : 'application/xml;charset=UTF-8' };
            } else {
                isStr = typeof body === 'string' || !(isObject(body));
                extracted = extractBody(body, false);
            }
            var act = listGet(s.headers, 'content-type');
            if (act !== null) {
                if (isDoc || isStr) {
                    var rec = parseMime(act);
                    if (rec && rec.params.has('charset') && rec.params.get('charset').toLowerCase() !== 'utf-8') {
                        rec.params.set('charset', 'UTF-8');
                        listSet(s.headers, 'Content-Type', serializeMime(rec));
                    }
                }
            } else if (extracted.type !== null) s.headers.push(['Content-Type', extracted.type]);
        }
        s.uploadListener = UP.get(s.upload).listened;
        var req = newRequestState(s.url);
        req.method = s.method;
        req.headerList = s.headers.map(function (h) { return h.slice(); });
        req.unsafe = true;
        req.body = extracted ? extracted.body : null;
        req.mode = 'cors';
        req.useCorsPreflight = s.uploadListener;
        req.credentials = s.withCredentials ? 'include' : 'same-origin';
        req.destination = '';
        s.uploadComplete = !req.body;
        s.timedOut = false;
        s.send = true;
        var gen = ++s.gen;
        var ctl = { aborted: false, sync: s.sync };
        s.ctl = ctl;
        var length = req.body && req.body.length ? req.body.length : 0;
        if (!s.sync) {
            progress(x, 'loadstart', 0, 0);
            if (!s.uploadComplete && s.uploadListener) progress(s.upload, 'loadstart', 0, length);
            if (s.state !== 'opened' || !s.send || gen !== s.gen) return;
            if (s.timeout) s.timer = global.setTimeout(function () {
                if (gen !== s.gen || !s.send) return;
                s.timedOut = true;
                terminate(s);
                requestError(x, s, 'timeout', new global.DOMException('The request timed out.', 'TimeoutError'));
            }, s.timeout);
            var started = Date.now();
            var onResp = function (resp) {
                rtLog(req.urlList[0] && req.urlList[0].href, started, resp, 'xmlhttprequest');
                if (ctl.aborted || gen !== s.gen) return;
                if (!s.uploadComplete) {
                    s.uploadComplete = true;
                    if (s.uploadListener) { progress(s.upload, 'progress', length, length); progress(s.upload, 'load', length, length); progress(s.upload, 'loadend', length, length); }
                    if (gen !== s.gen) return;
                }
                processResponse(x, s, resp, gen);
            };
            var onErr = function () { if (!ctl.aborted && gen === s.gen) requestError(x, s, 'error', null); };
            var goNet = function () { then(mainFetch(req, false, ctl), onResp, onErr); };
            /* (a controlled window's request: its service worker's fetch event first, as fetch()'s, sw.js) */
            var swp = null;
            try {
                var swc = typeof global.__cyberSwFetch === 'function' && global.navigator && global.navigator.serviceWorker ? global.navigator.serviceWorker.controller : null;
                if (swc) {
                    var bb = req.body && req.body.bytes ? req.body.bytes : null;
                    var rqo = new global.Request(String(req.urlList[0].href), { method: req.method, headers: req.headerList, credentials: req.credentials,
                        body: bb && req.method !== 'GET' && req.method !== 'HEAD' ? bb : undefined });
                    swp = global.__cyberSwFetch(rqo);
                }
            } catch (e) { swp = null; }
            if (swp) {
                then(swp, function (r) {
                    if (ctl.aborted || gen !== s.gen) return;
                    if (r && r.res) {
                        var st = Object.assign({}, r.res);
                        st.urlList = (r.res.urlList || []).map(function (u) { return typeof u === 'string' ? new global.URL(u) : u; });
                        if (!st.urlList.length) st.urlList = [req.urlList[0]];
                        st.headerList = (r.res.headerList || []).map(function (h) { return h.slice(); });
                        st.body = r.res.cachedBytes ? bodyFromBytes(new Uint8Array(r.res.cachedBytes)) : null;
                        delete st.cachedBytes;
                        onResp(st);
                    } else if (r && r.error) onErr();
                    else goNet();
                }, function () { goNet(); });
                return;
            }
            goNet();
            void started;
            return;
        }
        var syncStart = Date.now();
        var r = mainFetch(req, false, ctl);
        var resp = r && r.__s === 1 ? (r.ok ? r.v : networkError('error')) : networkError('error');
        rtLog(req.urlList[0] && req.urlList[0].href, syncStart, resp, 'xmlhttprequest');
        s.uploadComplete = true;
        processResponse(x, s, resp, gen);
    }, 0],
    abort: [function () {
        var s = xs(this);
        terminate(s);
        s.gen++;
        if ((s.state === 'opened' && s.send) || s.state === 'headers' || s.state === 'loading') {
            var sync = s.sync;
            s.sync = false;
            requestError(this, s, 'abort', null);
            s.sync = sync;
        }
        if (s.state === 'done') { s.state = 'unsent'; s.response = null; s.bytes = null; }
    }, 0],
    getResponseHeader: [function (name) {
        var s = xs(this);
        needX(arguments, 1, 'getResponseHeader');
        return listGet(headerListOf(s), byteString(name));
    }, 1],
    getAllResponseHeaders: [function () {
        var s = xs(this);
        return sortAndCombine(headerListOf(s)).map(function (h) { return h[0] + ': ' + h[1] + '\r\n'; }).join('');
    }, 0],
    overrideMimeType: [function (mime) {
        var s = xs(this);
        needX(arguments, 1, 'overrideMimeType');
        if (s.state === 'loading' || s.state === 'done') throw new global.DOMException("Failed to execute 'overrideMimeType' on 'XMLHttpRequest': MimeType cannot be overridden when the state is LOADING or DONE.", 'InvalidStateError');
        s.overrideMime = parseMime(String(mime)) || parseMime('application/octet-stream');
    }, 1]
});
iface('XMLHttpRequestEventTarget', XMLHttpRequestEventTarget, 0);
iface('XMLHttpRequestUpload', XMLHttpRequestUpload, 0);
iface('XMLHttpRequest', XMLHttpRequest, 0);
})();

/* ---- navigator.sendBeacon (Beacon 3.2) and fetchLater (Fetch 4.12 deferred fetching): keepalive requests through fetch ---- */
(function () {
    var nav = global.navigator, NP = nav && Object.getPrototypeOf(nav);
    var QUOTA = 65536;
    var inflight = 0;
    var schemeOk = function (u) { return u.protocol === 'http:' || u.protocol === 'https:'; };
    if (NP) {
        var sb = { sendBeacon: function (url, data) {
            if (arguments.length < 1) throw TE("Failed to execute 'sendBeacon' on 'Navigator': 1 argument required, but only 0 present.");
            var u = parseURL(String(url), envURL());
            if (u === null) throw TE("Failed to execute 'sendBeacon' on 'Navigator': Invalid URL '" + url + "'");
            if (!schemeOk(u)) throw TE("Failed to execute 'sendBeacon' on 'Navigator': Beacons are only supported over HTTP(S).");
            var init = { method: 'POST', keepalive: true, credentials: 'include', mode: 'no-cors', cache: 'no-store', redirect: 'follow' };
            var size = 0;
            if (data !== undefined && data !== null) {
                var ex = extractBody(data, true);
                size = ex.body.length || 0;
                init.body = data;
                /* (a type that is no CORS-safelisted one: a CORS request) */
                if (ex.type !== null && !corsSafelisted('content-type', ex.type)) init.mode = 'cors';
            }
            if (inflight + size > QUOTA) return false;
            inflight += size;
            var done = function () { inflight -= size; };
            try {
                var p = global.fetch(u.href, init);
                p.then(done, done);
            } catch (e) { done(); return false; }
            return true;
        } }.sendBeacon;
        Object.defineProperty(sb, '__cyberUrlChecked', { value: true });
        Object.defineProperty(NP, 'sendBeacon', { value: sb, writable: true, enumerable: true, configurable: true });
        if (Object.getOwnPropertyDescriptor(nav, 'sendBeacon')) { try { delete nav.sendBeacon; } catch (e) { } }
    }
    /* fetchLater: the request held until activateAfter passes or the document goes away */
    if (!global.document || typeof global.fetchLater === 'function') return;
    var trustworthyURL = function (u) {
        if (u.protocol === 'https:') return true;
        if (u.protocol !== 'http:') return false;
        var h = u.hostname;
        return h === 'localhost' || /\.localhost$/.test(h) || h === '127.0.0.1' || /^127\./.test(h) || h === '[::1]';
    };
    var FLR = new WeakMap();
    var FetchLaterResult = function () { throw TE("Failed to construct 'FetchLaterResult': Illegal constructor"); };
    Object.defineProperty(FetchLaterResult, 'name', { value: 'FetchLaterResult' });
    Object.defineProperty(FetchLaterResult.prototype, Symbol.toStringTag, { value: 'FetchLaterResult', configurable: true });
    var ga = function () { var d = FLR.get(this); if (!d) throw TE('Illegal invocation'); return d.activated; };
    Object.defineProperty(ga, 'name', { value: 'get activated' });
    Object.defineProperty(FetchLaterResult.prototype, 'activated', { get: ga, enumerable: true, configurable: true });
    Object.defineProperty(global, 'FetchLaterResult', { value: FetchLaterResult, writable: true, configurable: true });
    var pending = [];
    /* (the deferred-fetch quota: a document and its same-origin ancestors up to the top share one pool, 640 KiB less
     * the 128 KiB kept for cross-origin frames' minimal quota, at most 64 KiB of it for one request origin; a frame
     * of another origin than its parent has its own pool of the minimal 8 KiB) */
    var poolOf = function () {
        var w = global;
        for (;;) {
            var p = null;
            try { p = w.parent; } catch (e) { p = null; }
            if (!p || p === w) break;
            var same = false;
            try { same = p.location.origin === w.location.origin; } catch (e) { same = false; }
            if (!same) break;
            w = p;
        }
        var top = false;
        try { top = !w.parent || w.parent === w; } catch (e) { top = false; }
        if (!w.__cyberFLPool) Object.defineProperty(w, '__cyberFLPool', { value: { recs: [], total: top ? 524288 : 8192, perOrigin: top ? 65536 : 8192 }, configurable: true });
        return w.__cyberFLPool;
    };
    var poolFree = function (rec) { var p = rec.pool, i = p.recs.indexOf(rec); if (i >= 0) p.recs.splice(i, 1); };
    var send = function (rec) {
        if (rec.done) return;
        rec.done = true;
        poolFree(rec);
        var i = pending.indexOf(rec);
        if (i >= 0) pending.splice(i, 1);
        if (rec.timer) global.clearTimeout(rec.timer);
        rec.d.activated = true;
        try { global.fetch(rec.req).then(null, function () { }); } catch (e) { }
    };
    var flushAll = function () { pending.slice().forEach(send); };
    global.addEventListener('pagehide', flushAll, true);
    global.addEventListener('unload', flushAll, true);
    var fl = { fetchLater: function (input, init) {
        if (arguments.length < 1) throw TE("Failed to execute 'fetchLater' on 'Window': 1 argument required, but only 0 present.");
        var req = new global.Request(input, init);
        var r = RQ.get(req);
        var u = r.urlList[0];
        if (!trustworthyURL(u)) throw TE("Failed to execute 'fetchLater' on 'Window': fetchLater is only supported over potentially trustworthy HTTP(S) URLs.");
        if (r.body && r.body.stream) throw TE("Failed to execute 'fetchLater' on 'Window': A request with a ReadableStream body cannot be deferred.");
        var aa = init && typeof init === 'object' ? init.activateAfter : undefined;
        var after = null;
        if (aa !== undefined) {
            after = Number(aa);
            if (!isFinite(after)) throw TE("Failed to execute 'fetchLater' on 'Window': activateAfter must be finite.");
            if (after < 0) throw new RangeError("Failed to execute 'fetchLater' on 'Window': activateAfter cannot be negative.");
        }
        var sig = SIG.get(req);
        if (sig && sig.aborted) throw sig.reason !== undefined ? sig.reason : new global.DOMException('The operation was aborted.', 'AbortError');
        /* (its total request length against the deferred-fetch quota: URL, referrer, headers, body) */
        var size = u.href.length + (r.body ? r.body.length || 0 : 0);
        var rf = req.referrer;
        if (rf && rf !== 'about:client') size += rf.length;
        r.headerList.forEach(function (h) { size += h[0].length + h[1].length; });
        var pool = poolOf(), org = u.origin, usedAll = 0, usedOrg = 0;
        pool.recs.forEach(function (x) { usedAll += x.size; if (x.origin === org) usedOrg += x.size; });
        var avail = Math.max(0, Math.min(pool.total - usedAll, pool.perOrigin - usedOrg));
        if (size > avail) {
            var QE = global.QuotaExceededError;
            throw typeof QE === 'function' ? new QE("Failed to execute 'fetchLater' on 'Window': The deferred-fetching quota is exceeded.", { quota: avail, requested: size })
                : new global.DOMException("Failed to execute 'fetchLater' on 'Window': The deferred-fetching quota is exceeded.", 'QuotaExceededError');
        }
        var res = Object.create(FetchLaterResult.prototype), d = { activated: false };
        FLR.set(res, d);
        var rec = { req: new global.Request(req, { keepalive: true }), d: d, size: size, origin: org, pool: pool, done: false, timer: 0 };
        pool.recs.push(rec);
        pending.push(rec);
        if (after !== null) rec.timer = global.setTimeout(function () { send(rec); }, after);
        if (sig) sig.addEventListener('abort', function () {
            if (rec.done) return;
            rec.done = true;
            poolFree(rec);
            var i = pending.indexOf(rec);
            if (i >= 0) pending.splice(i, 1);
            if (rec.timer) global.clearTimeout(rec.timer);
        });
        return res;
    } }.fetchLater;
    Object.defineProperty(fl, 'length', { value: 1 });
    Object.defineProperty(global, 'fetchLater', { value: fl, writable: true, enumerable: true, configurable: true });
    if (global.__cyberSecureOnly) { global.__cyberSecureOnly.push('fetchLater'); global.__cyberSecureOnly.push('FetchLaterResult'); }
})();

/* ---- URLs that do not parse: what each API throws for them (url/failure.html) ---- */
(function () {
    var bad = function (u) { return parseURL(String(u), envURL()) === null; };
    var wrapFn = function (o, k, check) {
        if (!o) return;
        var d = Object.getOwnPropertyDescriptor(o, k);
        if (!d || typeof d.value !== 'function' || d.value.__cyberUrlChecked) return;
        var f = d.value;
        var w = { [k]: function () { check.apply(this, arguments); return f.apply(this, arguments); } }[k];
        Object.defineProperty(w, 'length', { value: f.length });
        Object.defineProperty(w, '__cyberUrlChecked', { value: true });
        Object.defineProperty(o, k, { value: w, writable: d.writable, enumerable: d.enumerable, configurable: d.configurable });
    };
    var syntax = function (what, u) { throw new global.DOMException("Failed to execute '" + what + "': Invalid URL '" + u + "'", 'SyntaxError'); };
    if (global.XMLHttpRequest) wrapFn(global.XMLHttpRequest.prototype, 'open', function (m, u) { if (arguments.length >= 2 && bad(u)) syntax('open', u); });
    if (global.navigator) {
        var nav = global.navigator, np = Object.getPrototypeOf(nav);
        var check = function (u) { if (arguments.length >= 1 && bad(u)) throw TE("Failed to execute 'sendBeacon' on 'Navigator': Invalid URL '" + u + "'"); };
        if (Object.getOwnPropertyDescriptor(nav, 'sendBeacon')) wrapFn(nav, 'sendBeacon', check);
        else wrapFn(np, 'sendBeacon', check);
    }
    if (global.document && typeof global.open === 'function') {
        var own = Object.getOwnPropertyDescriptor(global, 'open') ? global : Object.getPrototypeOf(global);
        wrapFn(own, 'open', function (u) { if (u !== undefined && String(u) !== '' && bad(u)) syntax('open', u); });
    }
    /* (Location: href's setter, assign, replace; the window's location setter forwards to href) */
    var loc = null;
    try { loc = global.location; } catch (e) { }
    if (loc && global.document) {
        var targets = [loc, global.Location && global.Location.prototype];
        targets.forEach(function (o) {
            if (!o) return;
            var d = Object.getOwnPropertyDescriptor(o, 'href');
            if (d && d.set && !d.set.__cyberUrlChecked) {
                var s0 = d.set;
                var s1 = { set: function (v) { var u = String(v); if (bad(u)) syntax('href', u); return s0.call(this, v); } }.set;
                Object.defineProperty(s1, 'name', { value: s0.name || 'set href' });
                Object.defineProperty(s1, '__cyberUrlChecked', { value: true });
                try { Object.defineProperty(o, 'href', { get: d.get, set: s1, enumerable: d.enumerable, configurable: d.configurable }); } catch (e) { }
            }
            ['assign', 'replace'].forEach(function (k) { try { wrapFn(o, k, function (u) { if (arguments.length >= 1 && bad(u)) syntax(k, u); }); } catch (e) { } });
        });
        var wd = Object.getOwnPropertyDescriptor(global, 'location');
        if (wd && wd.set && !wd.set.__cyberUrlChecked) {
            var ws0 = wd.set;
            var ws1 = { set: function (v) { var u = String(v); if (bad(u)) syntax('location', u); return ws0.call(this, v); } }.set;
            Object.defineProperty(ws1, 'name', { value: ws0.name || 'set location' });
            Object.defineProperty(ws1, '__cyberUrlChecked', { value: true });
            try { Object.defineProperty(global, 'location', { get: wd.get, set: ws1, enumerable: wd.enumerable, configurable: wd.configurable }); } catch (e) { }
        }
    }
})();

/* (for the engine's own: MIME types, data: URLs and Response objects) */
Object.defineProperty(global, '__cyberFetch', { configurable: true, value: {
    parseMime: function (s) { var m = parseMime(String(s)); return m ? serializeMime(m) : null; },
    parseMimeRecord: parseMime, serializeMime: serializeMime, processDataURL: processDataURL, extractMime: extractMime,
    /* (cache_storage.js: requests and responses as records, and back as objects of this realm) */
    /* (sw.js: a request as its fetch event has it, main fetch's referrer policy and referrer steps done) */
    swPrepare: function (rec) {
        if (rec.referrerPolicy === '') rec.referrerPolicy = docPolicy() || 'strict-origin-when-cross-origin';
        if (rec.referrer !== 'no-referrer') { try { rec.referrer = determineReferrer(rec); } catch (e) { } }
        return rec;
    },
    cacheRequest: function (req) {
        var s = rq(req), c = Object.assign({}, s);
        c.urlList = s.urlList.slice();
        c.headerList = s.headerList.map(function (h) { return h.slice(); });
        c.body = null;
        return c;
    },
    makeRequest: function (rec) {
        var c = Object.assign({}, rec);
        c.urlList = rec.urlList.slice();
        c.headerList = rec.headerList.map(function (h) { return h.slice(); });
        c.body = null;
        var o = Object.create(Request.prototype);
        RQ.set(o, c);
        var h = Object.create(Headers.prototype);
        HS.set(h, { list: c.headerList, guard: 'request' });
        HOBJ.set(o, h);
        SIG.set(o, new global.AbortController().signal);
        return o;
    },
    responseState: function (res) { return rs(res); },
    /* (dom_events.js: a form's POST, a navigation's request: no CORS for it, its redirects followed with their method) */
    navigation: function (req) { var s = rq(req); s.mode = 'navigate'; s.redirect = 'follow'; return req; },
    /* (the response read whole: its body used, a record of it with its bytes) */
    cacheResponse: function (res) {
        var s = rs(res);
        if (unusable(s.body)) return P.reject(TE('Response body is already used'));
        var copy = function (bytes) {
            var c = Object.assign({}, s);
            c.urlList = s.urlList.slice();
            c.headerList = s.headerList.map(function (h) { return h.slice(); });
            c.body = null;
            c.cachedBytes = bytes;
            if (s.internal) c.internal = s.internal;
            return c;
        };
        if (!s.body) return P.resolve(copy(null));
        return readAll(s.body).then(copy);
    },
    makeResponse: function (rec) {
        var c = Object.assign({}, rec);
        c.urlList = rec.urlList.slice();
        c.headerList = rec.headerList.map(function (h) { return h.slice(); });
        c.body = rec.cachedBytes ? bodyFromBytes(rec.cachedBytes) : null;
        delete c.cachedBytes;
        return makeResponseObject(c, 'immutable');
    }
} });
})
