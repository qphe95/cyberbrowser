/*
 * es_extras.js - ECMAScript built-ins the engine does not have natively, written to the spec's steps:
 * SuppressedError, DisposableStack, AsyncDisposableStack, Iterator.prototype[Symbol.dispose],
 * %AsyncIteratorPrototype%[Symbol.asyncDispose] (explicit resource management), Array.fromAsync,
 * Uint8Array base64/hex (fromBase64, fromHex, toBase64, toHex, setFromBase64, setFromHex).
 * Symbol.dispose and Symbol.asyncDispose are the engine's (well-known symbols, quickjs-atom.h).
 * Installed into every realm before intl.js (platform_api_install, the test262 runner): fn(global).
 */
(function (global) {
'use strict';
var O = Object, defineProperty = O.defineProperty, getPrototypeOf = O.getPrototypeOf, create = O.create;
var P = global.Promise, Pthen = P.prototype.then, Presolve = P.resolve;
var SD = Symbol.dispose, SAD = Symbol.asyncDispose;
if (typeof SD !== 'symbol') return;
function TE(m) { return new TypeError(m); }
function isObject(x) { return x !== null && (typeof x === 'object' || typeof x === 'function'); }
function isCallable(x) { return typeof x === 'function'; }
/* a non-constructor function named name (built-in methods have no prototype and no [[Construct]]) */
function nc(name, len, f) {
    var m = { [name](...a) { return f.apply(this, a); } }[name];
    defineProperty(m, 'length', { value: len, configurable: true });
    return m;
}
function method(o, k, len, f) {
    var name = typeof k === 'symbol' ? '[' + k.description + ']' : k;
    var m = nc(name, len, f);
    defineProperty(o, k, { value: m, writable: true, enumerable: false, configurable: true });
    return m;
}
function getter(o, k, f) {
    var g = nc('get ' + k, 0, f);
    defineProperty(o, k, { get: g, set: undefined, enumerable: false, configurable: true });
}
function data(o, k, v) { defineProperty(o, k, { value: v, writable: true, enumerable: false, configurable: true }); }
function getMethod(v, k) { var f = v[k]; if (f === undefined || f === null) return undefined; if (!isCallable(f)) throw TE(String(k.description || k) + ' is not a function'); return f; }
function isConstructor(f) {
    if (!isCallable(f)) return false;
    try { Reflect.construct(String, [], f); return true; } catch (e) { return false; }
}
function protoFrom(newTarget, dflt) {
    var p = newTarget.prototype;
    return isObject(p) ? p : dflt;
}
var slots = new WeakMap();
function slotOf(o, kind, msg) {
    var s = isObject(o) ? slots.get(o) : undefined;
    if (!s || s.kind !== kind) throw TE(msg || ('not a ' + kind));
    return s;
}

/* ---- SuppressedError ---- */
var ErrorCtor = global.Error;
var SuppressedError = function SuppressedError(error, suppressed, message) {
    var nt = new.target || SuppressedError;
    var o = Reflect.construct(ErrorCtor, [], nt);
    if (getPrototypeOf(o) === ErrorCtor.prototype || !isObject(nt.prototype)) O.setPrototypeOf(o, protoFrom(nt, SuppressedErrorProto));
    if (message !== undefined) data(o, 'message', String(message));
    data(o, 'error', error);
    data(o, 'suppressed', suppressed);
    return o;
};
var SuppressedErrorProto = create(ErrorCtor.prototype);
O.setPrototypeOf(SuppressedError, ErrorCtor);
defineProperty(SuppressedError, 'prototype', { value: SuppressedErrorProto, writable: false, enumerable: false, configurable: false });
data(SuppressedErrorProto, 'constructor', SuppressedError);
data(SuppressedErrorProto, 'name', 'SuppressedError');
data(SuppressedErrorProto, 'message', '');
data(global, 'SuppressedError', SuppressedError);
function newSuppressed(error, suppressed) {
    var o = Reflect.construct(ErrorCtor, [], SuppressedError);
    O.setPrototypeOf(o, SuppressedErrorProto);
    data(o, 'error', error);
    data(o, 'suppressed', suppressed);
    return o;
}

/* ---- resources ---- */
/* AddDisposableResource: hint 'sync' | 'async' */
function getDisposeMethod(v, hint) {
    if (hint === 'async') {
        var m = getMethod(v, SAD);
        if (m === undefined) {
            var sm = getMethod(v, SD);
            if (sm === undefined) return undefined;
            return function () {
                var self = this;
                return new P(function (res, rej) {
                    try { sm.call(self); res(undefined); } catch (e) { rej(e); }
                });
            };
        }
        return m;
    }
    return getMethod(v, SD);
}
function addResource(list, v, hint, m) {
    if (m === undefined) {
        if (v === null || v === undefined) { if (hint === 'async') list.push({ value: undefined, method: undefined, hint: hint }); return; }
        if (!isObject(v)) throw TE('a disposable resource must be an object');
        m = getDisposeMethod(v, hint);
        if (m === undefined) throw TE('the resource has no ' + (hint === 'async' ? 'Symbol.asyncDispose or ' : '') + 'Symbol.dispose method');
    }
    list.push({ value: v, method: m, hint: hint });
}
/* DisposeResources (sync): completion { thrown, value } */
function disposeSync(list, completion) {
    for (var i = list.length - 1; i >= 0; i--) {
        var r = list[i];
        if (r.method === undefined) continue;
        try { r.method.call(r.value); }
        catch (e) { completion = completion.thrown ? { thrown: true, value: newSuppressed(e, completion.value) } : { thrown: true, value: e }; }
    }
    list.length = 0;
    if (completion.thrown) throw completion.value;
    return completion.value;
}
async function disposeAsync(list, completion) {
    var needsAwait = false, hasAwaited = false;
    for (var i = list.length - 1; i >= 0; i--) {
        var r = list[i];
        try {
            if (r.method === undefined) { needsAwait = true; continue; }
            var res = r.method.call(r.value);
            if (r.hint === 'async') { await res; hasAwaited = true; }
        } catch (e) { completion = completion.thrown ? { thrown: true, value: newSuppressed(e, completion.value) } : { thrown: true, value: e }; }
    }
    if (needsAwait && !hasAwaited) await undefined;
    list.length = 0;
    if (completion.thrown) throw completion.value;
    return completion.value;
}

/* ---- using declarations: the engine's helpers (quickjs.c js_parse_using_rest) ---- */
if (typeof global.__cyberUsingHelpers === 'function') {
    var usingHelpers = create(null);
    usingHelpers.next = function () { return []; };
    usingHelpers.add = function (list, value, isAsync) { addResource(list, value, isAsync ? 'async' : 'sync'); return value; };
    usingHelpers['return'] = function (list, isAsync) { return isAsync ? disposeAsync(list, { thrown: false, value: undefined }) : disposeSync(list, { thrown: false, value: undefined }); };
    usingHelpers['throw'] = function (list, error, isAsync) { return isAsync ? disposeAsync(list, { thrown: true, value: error }) : disposeSync(list, { thrown: true, value: error }); };
    global.__cyberUsingHelpers(usingHelpers);
}
try { delete global.__cyberUsingHelpers; } catch (e) { }

/* ---- DisposableStack ---- */
var DisposableStack = function DisposableStack() {
    if (!new.target) throw TE("Constructor DisposableStack requires 'new'");
    var o = create(protoFrom(new.target, DSProto));
    slots.set(o, { kind: 'DS', disposed: false, list: [] });
    return o;
};
var DSProto = DisposableStack.prototype;
defineProperty(DisposableStack, 'prototype', { writable: false });
function ds(o) { return slotOf(o, 'DS', 'not a DisposableStack'); }
function live(s) { if (s.disposed) throw new ReferenceError('the stack is already disposed'); }
getter(DSProto, 'disposed', function () { return ds(this).disposed; });
var dsDispose = method(DSProto, 'dispose', 0, function () {
    var s = ds(this);
    if (s.disposed) return undefined;
    s.disposed = true;
    return disposeSync(s.list, { thrown: false, value: undefined });
});
method(DSProto, 'use', 1, function (value) { var s = ds(this); live(s); addResource(s.list, value, 'sync'); return value; });
method(DSProto, 'adopt', 2, function (value, onDispose) {
    var s = ds(this); live(s);
    if (!isCallable(onDispose)) throw TE('onDispose is not a function');
    addResource(s.list, undefined, 'sync', function () { return onDispose.call(undefined, value); });
    return value;
});
method(DSProto, 'defer', 1, function (onDispose) {
    var s = ds(this); live(s);
    if (!isCallable(onDispose)) throw TE('onDispose is not a function');
    addResource(s.list, undefined, 'sync', onDispose);
    return undefined;
});
method(DSProto, 'move', 0, function () {
    var s = ds(this); live(s);
    var n = create(DSProto);
    slots.set(n, { kind: 'DS', disposed: false, list: s.list });
    s.list = []; s.disposed = true;
    return n;
});
defineProperty(DSProto, SD, { value: dsDispose, writable: true, enumerable: false, configurable: true });
defineProperty(DSProto, Symbol.toStringTag, { value: 'DisposableStack', writable: false, enumerable: false, configurable: true });
data(global, 'DisposableStack', DisposableStack);

/* ---- AsyncDisposableStack ---- */
var AsyncDisposableStack = function AsyncDisposableStack() {
    if (!new.target) throw TE("Constructor AsyncDisposableStack requires 'new'");
    var o = create(protoFrom(new.target, ADSProto));
    slots.set(o, { kind: 'ADS', disposed: false, list: [] });
    return o;
};
var ADSProto = AsyncDisposableStack.prototype;
defineProperty(AsyncDisposableStack, 'prototype', { writable: false });
function ads(o) { return slotOf(o, 'ADS', 'not an AsyncDisposableStack'); }
getter(ADSProto, 'disposed', function () { return ads(this).disposed; });
var adsDispose = method(ADSProto, 'disposeAsync', 0, function () {
    var self = this;
    var s;
    try { s = ads(self); } catch (e) { return P.reject(e); }
    if (s.disposed) return Presolve.call(P, undefined);
    s.disposed = true;
    return disposeAsync(s.list, { thrown: false, value: undefined });
});
method(ADSProto, 'use', 1, function (value) { var s = ads(this); live(s); addResource(s.list, value, 'async'); return value; });
method(ADSProto, 'adopt', 2, function (value, onDisposeAsync) {
    var s = ads(this); live(s);
    if (!isCallable(onDisposeAsync)) throw TE('onDisposeAsync is not a function');
    addResource(s.list, undefined, 'async', function () { return onDisposeAsync.call(undefined, value); });
    return value;
});
method(ADSProto, 'defer', 1, function (onDisposeAsync) {
    var s = ads(this); live(s);
    if (!isCallable(onDisposeAsync)) throw TE('onDisposeAsync is not a function');
    addResource(s.list, undefined, 'async', onDisposeAsync);
    return undefined;
});
method(ADSProto, 'move', 0, function () {
    var s = ads(this); live(s);
    var n = create(ADSProto);
    slots.set(n, { kind: 'ADS', disposed: false, list: s.list });
    s.list = []; s.disposed = true;
    return n;
});
defineProperty(ADSProto, SAD, { value: adsDispose, writable: true, enumerable: false, configurable: true });
defineProperty(ADSProto, Symbol.toStringTag, { value: 'AsyncDisposableStack', writable: false, enumerable: false, configurable: true });
data(global, 'AsyncDisposableStack', AsyncDisposableStack);

/* ---- iterators ---- */
var IteratorProto = getPrototypeOf(getPrototypeOf([][Symbol.iterator]()));
if (!O.prototype.hasOwnProperty.call(IteratorProto, SD)) {
    method(IteratorProto, SD, 0, function () {
        var r = getMethod(this, 'return');
        if (r !== undefined) r.call(this);
        return undefined;
    });
}
var AsyncIteratorProto = getPrototypeOf(getPrototypeOf((async function* () { })()).constructor.prototype);
try { AsyncIteratorProto = getPrototypeOf(getPrototypeOf(getPrototypeOf((async function* () { })()))); } catch (e) { }
if (AsyncIteratorProto && !O.prototype.hasOwnProperty.call(AsyncIteratorProto, SAD)) {
    method(AsyncIteratorProto, SAD, 0, function () {
        var o = this;
        return new P(function (res, rej) {
            try {
                var r = getMethod(o, 'return');
                if (r === undefined) { res(undefined); return; }
                var v = r.call(o, undefined);
                Pthen.call(Presolve.call(P, v), function () { res(undefined); }, rej);
            } catch (e) { rej(e); }
        });
    });
}

/* ---- Array.fromAsync ---- */
async function asyncIteratorClose(iter, completion) {
    var r;
    try { r = getMethod(iter, 'return'); } catch (e) { if (completion.thrown) throw completion.value; throw e; }
    if (r === undefined) { if (completion.thrown) throw completion.value; return completion.value; }
    var inner, innerThrew = false;
    try { inner = await r.call(iter); } catch (e) { inner = e; innerThrew = true; }
    if (completion.thrown) throw completion.value;
    if (innerThrew) throw inner;
    if (!isObject(inner)) throw TE('iterator result is not an object');
    return completion.value;
}
async function fromAsync(C, items, mapfn, thisArg) {
    var mapping = mapfn !== undefined;
    if (mapping && !isCallable(mapfn)) throw TE('mapfn is not a function');
    if (items === null || items === undefined) throw TE('items is null or undefined');
    var usingAsync = getMethod(items, Symbol.asyncIterator), usingSync;
    if (usingAsync === undefined) usingSync = getMethod(items, Symbol.iterator);
    var A, k = 0;
    if (usingAsync !== undefined || usingSync !== undefined) {
        var iter = (usingAsync || usingSync).call(items);
        if (!isObject(iter)) throw TE('iterator is not an object');
        var next = iter.next, sync = usingAsync === undefined;
        A = isConstructor(C) ? new C() : [];
        for (;;) {
            if (k >= 9007199254740991) return asyncIteratorClose(iter, { thrown: true, value: TE('too many elements') });
            var res = next.call(iter);
            if (!sync) res = await res;
            if (!isObject(res)) throw TE('iterator result is not an object');
            var done = !!res.done;
            if (done) { A.length = k; return A; }
            var v = res.value;
            if (sync) {
                try { v = await v; } catch (e) { return asyncIteratorClose(iter, { thrown: true, value: e }); }
            }
            var mv;
            if (mapping) {
                try { mv = mapfn.call(thisArg, v, k); mv = await mv; }
                catch (e) { if (sync) { closeSync(iter); throw e; } return asyncIteratorClose(iter, { thrown: true, value: e }); }
            } else mv = v;
            try { defineProperty(A, String(k), { value: mv, writable: true, enumerable: true, configurable: true }); }
            catch (e) { if (sync) { closeSync(iter); throw e; } return asyncIteratorClose(iter, { thrown: true, value: e }); }
            k++;
        }
    }
    var arrayLike = O(items), len = toLength(arrayLike.length);
    A = isConstructor(C) ? new C(len) : new Array(len);
    for (; k < len; k++) {
        var kv = await arrayLike[k];
        var m2 = mapping ? await mapfn.call(thisArg, kv, k) : kv;
        defineProperty(A, String(k), { value: m2, writable: true, enumerable: true, configurable: true });
    }
    A.length = len;
    return A;
}
function closeSync(iter) { try { var r = iter.return; if (r !== undefined && r !== null) r.call(iter); } catch (e) { } }
function toLength(v) { var n = +v; if (n !== n || n <= 0) return 0; n = Math.floor(n); return Math.min(n, 9007199254740991); }
if (typeof global.Array.fromAsync !== 'function') {
    method(global.Array, 'fromAsync', 1, function (items, mapfn, thisArg) { return fromAsync(this, items, mapfn, thisArg); });
}

/* ---- Uint8Array base64 / hex ---- */
var U8 = global.Uint8Array, TAProto = getPrototypeOf(U8.prototype);
var taTag = O.getOwnPropertyDescriptor(TAProto, Symbol.toStringTag).get;
var taAt = TAProto.at, taLength = O.getOwnPropertyDescriptor(TAProto, 'length').get;
var taBuffer = O.getOwnPropertyDescriptor(TAProto, 'buffer').get, taOffset = O.getOwnPropertyDescriptor(TAProto, 'byteOffset').get;
function validateU8(ta) { if (!isObject(ta) || taTag.call(ta) !== 'Uint8Array') throw TE('not a Uint8Array'); }
var abImmutable = (O.getOwnPropertyDescriptor(ArrayBuffer.prototype, 'immutable') || {}).get;
/* (setFromBase64/setFromHex write: not into an immutable buffer) */
function validateU8Write(ta) { validateU8(ta); if (abImmutable && abImmutable.call(taBuffer.call(ta))) throw TE('the Uint8Array is backed by an immutable ArrayBuffer'); }
function u8Bytes(ta) {
    taAt.call(ta, 0);   /* (throws for a detached or out-of-bounds array) */
    return new U8(taBuffer.call(ta), taOffset.call(ta), taLength.call(ta));
}
function optsObject(o) { if (o === undefined) return create(null); if (isObject(o)) return o; throw TE('options must be an object'); }
function getAlphabet(o) { var a = o.alphabet; if (a === undefined) return 'base64'; if (a !== 'base64' && a !== 'base64url') throw TE('alphabet must be "base64" or "base64url"'); return a; }
function getLastChunk(o) { var a = o.lastChunkHandling; if (a === undefined) return 'loose'; if (a !== 'loose' && a !== 'strict' && a !== 'stop-before-partial') throw TE('invalid lastChunkHandling'); return a; }
var B64 = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
function isWs(c) { return c === 0x09 || c === 0x0a || c === 0x0c || c === 0x0d || c === 0x20; }
function skipWs(s, i) { while (i < s.length && isWs(s.charCodeAt(i))) i++; return i; }
function decodeChunk(chunk, throwOnExtra) {
    var n = chunk.length;
    if (n === 2) chunk += 'AA'; else if (n === 3) chunk += 'A';
    var v = 0;
    for (var i = 0; i < 4; i++) v = v * 64 + B64.indexOf(chunk.charAt(i));
    var b = [v >> 16 & 255, v >> 8 & 255, v & 255];
    if (n === 2) { if (throwOnExtra && b[1] !== 0) return null; return [b[0]]; }
    if (n === 3) { if (throwOnExtra && b[2] !== 0) return null; return [b[0], b[1]]; }
    return b;
}
function fromBase64(s, alphabet, last, maxLength) {
    var err = function () { return { read: read, bytes: bytes, error: new SyntaxError('invalid base64 string') }; };
    var read = 0, bytes = [], chunk = '', index = 0, length = s.length;
    if (maxLength === 0) return { read: 0, bytes: [], error: null };
    for (;;) {
        index = skipWs(s, index);
        if (index === length) {
            if (chunk.length > 0) {
                if (last === 'stop-before-partial') return { read: read, bytes: bytes, error: null };
                if (last === 'loose') {
                    if (chunk.length === 1) return err();
                    bytes = bytes.concat(decodeChunk(chunk, false));
                } else return err();
            }
            return { read: length, bytes: bytes, error: null };
        }
        var c = s.charAt(index);
        index++;
        if (c === '=') {
            if (chunk.length < 2) return err();
            index = skipWs(s, index);
            if (chunk.length === 2) {
                if (index === length) {
                    if (last === 'stop-before-partial') return { read: read, bytes: bytes, error: null };
                    return err();
                }
                if (s.charAt(index) === '=') index = skipWs(s, index + 1);
            }
            if (index < length) return err();
            var d = decodeChunk(chunk, last === 'strict');
            if (!d) return err();
            bytes = bytes.concat(d);
            return { read: length, bytes: bytes, error: null };
        }
        if (alphabet === 'base64url') {
            if (c === '+' || c === '/') return err();
            if (c === '-') c = '+'; else if (c === '_') c = '/';
        }
        if (B64.indexOf(c) < 0) return err();
        var remaining = maxLength - bytes.length;
        if ((remaining === 1 && chunk.length === 2) || (remaining === 2 && chunk.length === 3)) return { read: read, bytes: bytes, error: null };
        chunk += c;
        if (chunk.length === 4) {
            bytes = bytes.concat(decodeChunk(chunk, false));
            chunk = '';
            read = index;
            if (bytes.length === maxLength) return { read: read, bytes: bytes, error: null };
        }
    }
}
function fromHex(s, maxLength) {
    var length = s.length, bytes = [], read = 0;
    if (length % 2 !== 0) return { read: 0, bytes: [], error: new SyntaxError('hex string has an odd length') };
    while (read < length && bytes.length < maxLength) {
        var h = s.substr(read, 2);
        if (!/^[0-9a-fA-F]{2}$/.test(h)) return { read: read, bytes: bytes, error: new SyntaxError('invalid hex string') };
        read += 2;
        bytes.push(parseInt(h, 16));
    }
    return { read: read, bytes: bytes, error: null };
}
if (typeof U8.fromBase64 !== 'function') {
    method(U8, 'fromBase64', 1, function (string, options) {
        if (typeof string !== 'string') throw TE('argument must be a string');
        var o = optsObject(options), alphabet = getAlphabet(o), last = getLastChunk(o);
        var r = fromBase64(string, alphabet, last, 9007199254740991);
        if (r.error) throw r.error;
        var ta = new U8(r.bytes.length);
        for (var i = 0; i < r.bytes.length; i++) ta[i] = r.bytes[i];
        return ta;
    });
    method(U8, 'fromHex', 1, function (string) {
        if (typeof string !== 'string') throw TE('argument must be a string');
        var r = fromHex(string, 9007199254740991);
        if (r.error) throw r.error;
        var ta = new U8(r.bytes.length);
        for (var i = 0; i < r.bytes.length; i++) ta[i] = r.bytes[i];
        return ta;
    });
    method(U8.prototype, 'toBase64', 0, function (options) {
        validateU8(this);
        var o = optsObject(options), alphabet = getAlphabet(o), omit = !!o.omitPadding;
        var b = u8Bytes(this), out = '', A = alphabet === 'base64url' ? B64.slice(0, 62) + '-_' : B64;
        for (var i = 0; i < b.length; i += 3) {
            var n = b.length - i, v = (b[i] << 16) | ((n > 1 ? b[i + 1] : 0) << 8) | (n > 2 ? b[i + 2] : 0);
            out += A.charAt(v >> 18 & 63) + A.charAt(v >> 12 & 63);
            out += n > 1 ? A.charAt(v >> 6 & 63) : (omit ? '' : '=');
            out += n > 2 ? A.charAt(v & 63) : (omit ? '' : '=');
        }
        return out;
    });
    method(U8.prototype, 'toHex', 0, function () {
        validateU8(this);
        var b = u8Bytes(this), out = '';
        for (var i = 0; i < b.length; i++) out += (b[i] < 16 ? '0' : '') + b[i].toString(16);
        return out;
    });
    method(U8.prototype, 'setFromBase64', 1, function (string, options) {
        validateU8Write(this);
        if (typeof string !== 'string') throw TE('argument must be a string');
        var o = optsObject(options), alphabet = getAlphabet(o), last = getLastChunk(o);
        var into = u8Bytes(this);
        var r = fromBase64(string, alphabet, last, into.length);
        for (var i = 0; i < r.bytes.length; i++) into[i] = r.bytes[i];
        if (r.error) throw r.error;
        return { read: r.read, written: r.bytes.length };
    });
    method(U8.prototype, 'setFromHex', 1, function (string) {
        validateU8Write(this);
        if (typeof string !== 'string') throw TE('argument must be a string');
        var into = u8Bytes(this);
        var r = fromHex(string, into.length);
        for (var i = 0; i < r.bytes.length; i++) into[i] = r.bytes[i];
        if (r.error) throw r.error;
        return { read: r.read, written: r.bytes.length };
    });
}

/* ---- iterator chunking, includes, join ---- */
var nativeMap = IteratorProto.map;
function closeWith(o, error) {
    /* IteratorClose(iterated, throw completion): return's own errors are dropped */
    try { var r = o.return; if (r !== undefined && r !== null) r.call(o); } catch (e) { }
    throw error;
}
function iterDirect(o) { return { it: o, next: o.next, done: false }; }
function stepValue(rec) {
    var r = rec.next.call(rec.it);
    if (!isObject(r)) { rec.done = true; throw TE('iterator result is not an object'); }
    var d;
    try { d = !!r.done; } catch (e) { rec.done = true; throw e; }
    if (d) { rec.done = true; return { done: true }; }
    var v;
    try { v = r.value; } catch (e) { rec.done = true; throw e; }
    return { done: false, value: v };
}
/* an Iterator Helper (the engine's %IteratorHelperPrototype%) over a generator */
function helperFrom(gen, rec) {
    var src = {
        next: function () { return gen.next(); },
        'return': function () {
            /* (forwarded to the underlying iterator unless it is exhausted) */
            if (!rec.done) { rec.done = true; var r = getMethod(rec.it, 'return'); if (r !== undefined) { var x = r.call(rec.it); if (!isObject(x)) throw TE('iterator result is not an object'); } }
            return { done: true, value: undefined };
        }
    };
    return nativeMap.call(src, function (v) { return v; });
}
if (typeof nativeMap === 'function' && typeof IteratorProto.chunks !== 'function') {
    method(IteratorProto, 'chunks', 1, function (chunkSize) {
        var o = this;
        if (!isObject(o)) throw TE('Iterator.prototype.chunks called on a non-object');
        if (typeof chunkSize !== 'number') closeWith(o, TE('chunkSize must be a number'));
        if (!Number.isInteger(chunkSize)) closeWith(o, TE('chunkSize must be an integer'));
        if (chunkSize < 1 || chunkSize > 4294967295) closeWith(o, new RangeError('chunkSize out of range'));
        var rec = iterDirect(o);
        var gen = (function* () {
            for (;;) {
                var buf = [];
                for (;;) {
                    var s = stepValue(rec);
                    if (s.done) { if (buf.length) yield buf; return; }
                    buf.push(s.value);
                    if (buf.length === chunkSize) break;
                }
                yield buf;
            }
        })();
        return helperFrom(gen, rec);
    });
    method(IteratorProto, 'windows', 1, function (windowSize, undersized) {
        var o = this;
        if (!isObject(o)) throw TE('Iterator.prototype.windows called on a non-object');
        if (typeof windowSize !== 'number') closeWith(o, TE('windowSize must be a number'));
        if (!Number.isInteger(windowSize)) closeWith(o, TE('windowSize must be an integer'));
        if (windowSize < 1 || windowSize > 4294967295) closeWith(o, new RangeError('windowSize out of range'));
        if (undersized === undefined) undersized = 'only-full';
        if (undersized !== 'only-full' && undersized !== 'allow-partial') closeWith(o, TE('undersized must be "only-full" or "allow-partial"'));
        var rec = iterDirect(o);
        var gen = (function* () {
            var buf = [];
            for (;;) {
                var s = stepValue(rec);
                if (s.done) { if (undersized === 'allow-partial' && buf.length && buf.length < windowSize) yield buf.slice(); return; }
                if (buf.length === windowSize) buf.shift();
                buf.push(s.value);
                if (buf.length === windowSize) yield buf.slice();
            }
        })();
        return helperFrom(gen, rec);
    });
}
if (typeof IteratorProto.includes !== 'function') {
    method(IteratorProto, 'includes', 1, function (search, skipped) {
        var o = this;
        if (!isObject(o)) throw TE('Iterator.prototype.includes called on a non-object');
        var toSkip = 0;
        if (skipped !== undefined) {
            if (typeof skipped !== 'number' || (skipped === skipped && isFinite(skipped) && !Number.isInteger(skipped)) || skipped !== skipped) closeWith(o, TE('skippedElements must be an integral number or Infinity'));
            toSkip = skipped;
        }
        if (toSkip < 0) closeWith(o, new RangeError('skippedElements must not be negative'));
        if (isFinite(toSkip) && toSkip > 9007199254740991) closeWith(o, new RangeError('skippedElements is too large'));
        var rec = iterDirect(o), n = 0;
        for (;;) {
            var s = stepValue(rec);
            if (s.done) return false;
            if (n < toSkip) { n++; continue; }
            var v = s.value;
            if (v === search || (v !== v && search !== search)) {
                var r = getMethod(o, 'return');
                if (r !== undefined) { var x = r.call(o); if (!isObject(x)) throw TE('iterator result is not an object'); }
                return true;
            }
        }
    });
}
if (typeof IteratorProto.join !== 'function') {
    method(IteratorProto, 'join', 1, function (separator) {
        var o = this;
        if (!isObject(o)) throw TE('Iterator.prototype.join called on a non-object');
        var sep = ',';
        if (separator !== undefined) { try { sep = String(typeof separator === 'symbol' ? (function () { throw TE('cannot convert a Symbol to a string'); })() : separator); } catch (e) { closeWith(o, e); } }
        var rec = iterDirect(o), out = '', first = true;
        for (;;) {
            var s = stepValue(rec);
            if (s.done) return out;
            if (!first) out += sep;
            var v = s.value;
            if (v !== null && v !== undefined) {
                try { if (typeof v === 'symbol') throw TE('cannot convert a Symbol to a string'); out += String(v); } catch (e) { closeWith(o, e); }
            }
            first = false;
        }
    });
}

/* ---- Promise.allKeyed, Promise.allSettledKeyed ---- */
function newCapability(C) {
    if (!isConstructor(C)) throw TE('Promise capability constructor is not a constructor');
    var cap = { resolve: undefined, reject: undefined };
    var executor = (function () {
        return (res, rej) => {
            if (cap.resolve !== undefined) throw TE('resolve already set');
            if (cap.reject !== undefined) throw TE('reject already set');
            cap.resolve = res; cap.reject = rej;
        };
    })();
    cap.promise = new C(executor);
    if (!isCallable(cap.resolve)) throw TE('resolve is not a function');
    if (!isCallable(cap.reject)) throw TE('reject is not a function');
    return cap;
}
function keyedResult(keys, values) {
    var r = create(null);
    for (var i = 0; i < keys.length; i++) defineProperty(r, keys[i], { value: values[i], writable: true, enumerable: true, configurable: true });
    return r;
}
function performKeyed(settled, promises, C, cap, promiseResolve) {
    var allKeys = Reflect.ownKeys(promises), keys = [], values = [], remaining = { n: 1 }, index = 0;
    for (var i = 0; i < allKeys.length; i++) {
        var key = allKeys[i], desc = Reflect.getOwnPropertyDescriptor(promises, key);
        if (desc === undefined || !desc.enumerable) continue;
        var value = promises[key];
        var next = promiseResolve.call(C, value);
        keys.push(key);
        values.push(undefined);
        var pair = (function (idx) {
            var called = false;
            var f = (x) => {
                if (called) return undefined;
                called = true;
                values[idx] = settled ? { status: 'fulfilled', value: x } : x;
                if (--remaining.n === 0) return cap.resolve.call(undefined, keyedResult(keys, values));
                return undefined;
            };
            var r = (x) => {
                if (called) return undefined;
                called = true;
                values[idx] = { status: 'rejected', reason: x };
                if (--remaining.n === 0) return cap.resolve.call(undefined, keyedResult(keys, values));
                return undefined;
            };
            defineProperty(f, 'name', { value: '', configurable: true });
            defineProperty(r, 'name', { value: '', configurable: true });
            return [f, r];
        })(index);
        var onF = pair[0], onR = settled ? pair[1] : cap.reject;
        remaining.n++;
        var then = next.then;
        then.call(next, onF, onR);
        index++;
    }
    if (--remaining.n === 0) cap.resolve.call(undefined, keyedResult(keys, values));
    return cap.promise;
}
function keyedCombinator(name, settled) {
    method(P, name, 1, function (promises) {
        var C = this, cap = newCapability(C), promiseResolve;
        try {
            promiseResolve = C.resolve;
            if (!isCallable(promiseResolve)) throw TE('Promise resolve is not a function');
        } catch (e) { cap.reject.call(undefined, e); return cap.promise; }
        if (!isObject(promises)) { cap.reject.call(undefined, TE('argument must be an object')); return cap.promise; }
        try { return performKeyed(settled, promises, C, cap, promiseResolve); }
        catch (e) { cap.reject.call(undefined, e); return cap.promise; }
    });
}
if (typeof P.allKeyed !== 'function') { keyedCombinator('allKeyed', false); keyedCombinator('allSettledKeyed', true); }

/* ---- Iterator.zip, Iterator.zipKeyed (joint iteration) ---- */
function iteratorClose(rec, completion) {
    /* completion: { thrown, value } */
    var r;
    try { r = getMethod(rec.it, 'return'); }
    catch (e) { if (completion.thrown) throw completion.value; throw e; }
    if (r === undefined) { if (completion.thrown) throw completion.value; return completion.value; }
    var inner, innerThrew = false;
    try { inner = r.call(rec.it); } catch (e) { innerThrew = true; inner = e; }
    if (completion.thrown) throw completion.value;
    if (innerThrew) throw inner;
    if (!isObject(inner)) throw TE('iterator result is not an object');
    return completion.value;
}
function closeAll(list, completion) {
    for (var i = list.length - 1; i >= 0; i--) {
        try { iteratorClose(list[i], completion); completion = { thrown: false, value: completion.value }; }
        catch (e) { completion = { thrown: true, value: e }; }
    }
    if (completion.thrown) throw completion.value;
    return completion.value;
}
function flattenable(v) {
    if (!isObject(v)) throw TE('expected an iterable object or iterator');
    var m = getMethod(v, Symbol.iterator), it = m === undefined ? v : m.call(v);
    if (!isObject(it)) throw TE('iterator is not an object');
    return iterDirect(it);
}
function zipOptions(options) {
    var o = optsObject(options), mode = o.mode;
    if (mode === undefined) mode = 'shortest';
    if (mode !== 'shortest' && mode !== 'longest' && mode !== 'strict') throw TE('mode must be "shortest", "longest" or "strict"');
    var pad;
    if (mode === 'longest') { pad = o.padding; if (pad !== undefined && !isObject(pad)) throw TE('padding must be an object'); }
    return { mode: mode, pad: pad };
}
function removeFrom(list, x) { var i = list.indexOf(x); if (i >= 0) list.splice(i, 1); }
function iteratorZip(iters, mode, padding, finish) {
    var open = iters.slice(), n = iters.length, cur = iters.slice();
    var gen = (function* () {
        if (n === 0) return;
        for (;;) {
            var results = [];
            for (var i = 0; i < n; i++) {
                var it = cur[i], value;
                if (it === null) value = padding[i];
                else {
                    var s;
                    try { s = stepValue(it); } catch (e) { removeFrom(open, it); closeAll(open, { thrown: true, value: e }); }
                    if (s.done) {
                        removeFrom(open, it);
                        if (mode === 'shortest') { closeAll(open, { thrown: false, value: undefined }); return; }
                        if (mode === 'strict') {
                            if (i !== 0) closeAll(open, { thrown: true, value: TE('iterators have different lengths') });
                            for (var k = 1; k < n; k++) {
                                var r;
                                try { r = cur[k].next.call(cur[k].it); if (!isObject(r)) throw TE('iterator result is not an object'); r = !!r.done; }
                                catch (e) { removeFrom(open, cur[k]); closeAll(open, { thrown: true, value: e }); }
                                if (r) removeFrom(open, cur[k]);
                                else closeAll(open, { thrown: true, value: TE('iterators have different lengths') });
                            }
                            return;
                        }
                        if (!open.length) return;
                        cur[i] = null;
                        value = padding[i];
                    } else value = s.value;
                }
                results.push(value);
            }
            var out = finish(results);
            var completed = false;
            try { yield out; completed = true; }
            finally { if (!completed) closeAll(open, { thrown: false, value: undefined }); }
        }
    })();
    var src = {
        next: function () { return gen.next(); },
        'return': function () {
            /* (before the first next: close the iterators; afterwards the generator's finally does) */
            var r = gen.return();
            if (!started.v) closeAll(open, { thrown: false, value: undefined });
            open.length = 0;
            return r;
        }
    };
    var started = { v: false };
    var origNext = src.next;
    src.next = function () { started.v = true; return origNext(); };
    return nativeMap.call(src, function (v) { return v; });
}
if (typeof nativeMap === 'function' && typeof global.Iterator === 'function' && typeof global.Iterator.zip !== 'function') {
    method(global.Iterator, 'zip', 1, function (iterables, options) {
        if (!isObject(iterables)) throw TE('iterables must be an object');
        var zo = zipOptions(options), iters = [], padding = [];
        var input = flattenableIterable(iterables), s;
        for (;;) {
            try { s = stepValue(input); } catch (e) { closeAll(iters, { thrown: true, value: e }); }
            if (s.done) break;
            var it;
            try { it = flattenable(s.value); } catch (e) { closeAll([input].concat(iters), { thrown: true, value: e }); }
            iters.push(it);
        }
        if (zo.mode === 'longest') {
            if (zo.pad === undefined) for (var i = 0; i < iters.length; i++) padding.push(undefined);
            else {
                var pi;
                try { pi = flattenableIterable(zo.pad); } catch (e) { closeAll(iters, { thrown: true, value: e }); }
                var using = true;
                for (var j = 0; j < iters.length; j++) {
                    if (using) {
                        var ps;
                        try { ps = stepValue(pi); } catch (e) { closeAll(iters, { thrown: true, value: e }); }
                        if (ps.done) using = false; else padding.push(ps.value);
                    }
                    if (!using) padding.push(undefined);
                }
                if (using) { try { iteratorClose(pi, { thrown: false, value: undefined }); } catch (e) { closeAll(iters, { thrown: true, value: e }); } }
            }
        }
        return iteratorZip(iters, zo.mode, padding, function (r) { return r; });
    });
    method(global.Iterator, 'zipKeyed', 1, function (iterables, options) {
        if (!isObject(iterables)) throw TE('iterables must be an object');
        var zo = zipOptions(options), iters = [], keys = [], padding = [];
        var all = Reflect.ownKeys(iterables);
        for (var i = 0; i < all.length; i++) {
            var key = all[i], desc, v;
            try { desc = Reflect.getOwnPropertyDescriptor(iterables, key); } catch (e) { closeAll(iters, { thrown: true, value: e }); }
            if (desc === undefined || !desc.enumerable) continue;
            try { v = iterables[key]; } catch (e) { closeAll(iters, { thrown: true, value: e }); }
            if (v === undefined) continue;
            var it;
            try { it = flattenable(v); } catch (e) { closeAll(iters, { thrown: true, value: e }); }
            keys.push(key); iters.push(it);
        }
        if (zo.mode === 'longest') {
            for (var j = 0; j < keys.length; j++) {
                if (zo.pad === undefined) padding.push(undefined);
                else { var pv; try { pv = zo.pad[keys[j]]; } catch (e) { closeAll(iters, { thrown: true, value: e }); } padding.push(pv); }
            }
        }
        return iteratorZip(iters, zo.mode, padding, function (r) { return keyedResult(keys, r); });
    });
}
/* ---- Atomics.waitAsync (async waiters of this agent; Atomics.notify wakes them too) ---- */
var At = global.Atomics;
if (At && typeof At.notify === 'function' && typeof At.waitAsync !== 'function') {
    var nativeNotify = At.notify, atLoad = At.load;
    var SAB = global.SharedArrayBuffer, sabByteLength = SAB && O.getOwnPropertyDescriptor(SAB.prototype, 'byteLength').get;
    var waiters = new Map();   /* buffer -> Map(byteIndex -> [waiter]) */
    var setT = typeof global.setTimeout === 'function' ? global.setTimeout : null;
    var now = function () { return Date.now(); };
    function isShared(buf) { if (!sabByteLength) return false; try { sabByteLength.call(buf); return true; } catch (e) { return false; } }
    function validateWaitable(ta) {
        if (!isObject(ta)) throw TE('not a typed array');
        var tag = taTag.call(ta);
        if (tag !== 'Int32Array' && tag !== 'BigInt64Array') throw TE('Atomics wait/notify need an Int32Array or BigInt64Array');
        taAt.call(ta, 0);
        return tag;
    }
    function toIndex(v) {
        var n = +v;
        if (typeof v === 'bigint' || typeof v === 'symbol') n = Number(v);
        n = n !== n ? 0 : Math.trunc(n);
        if (n < 0 || n > 9007199254740991) throw new RangeError('index out of range');
        return n;
    }
    function accessIndex(ta, index) {
        var len = taLength.call(ta), i = toIndex(index);
        if (i >= len) throw new RangeError('index out of range');
        return i;
    }
    function listFor(buf, byteIndex, make) {
        var m = waiters.get(buf);
        if (!m) { if (!make) return null; m = new Map(); waiters.set(buf, m); }
        var l = m.get(byteIndex);
        if (!l && make) { l = []; m.set(byteIndex, l); }
        return l;
    }
    function settle(w, how) {
        if (w.done) return;
        w.done = true;
        var l = listFor(w.buf, w.byteIndex, false);
        if (l) { var k = l.indexOf(w); if (k >= 0) l.splice(k, 1); }
        w.resolve(how);
    }
    method(At, 'waitAsync', 4, function (ta, index, value, timeout) {
        var tag = validateWaitable(ta), buf = taBuffer.call(ta);
        if (!isShared(buf)) throw TE('Atomics.waitAsync needs a SharedArrayBuffer');
        var i = accessIndex(ta, index);
        var v = tag === 'BigInt64Array' ? BigInt.asIntN(64, BigInt(value)) : (value | 0);
        var q = +timeout, t;
        if (typeof timeout === 'symbol' || typeof timeout === 'bigint') q = Number(timeout);
        if (q !== q || q === Infinity) t = Infinity; else if (q === -Infinity) t = 0; else t = Math.max(q, 0);
        var res;
        var promise = new P(function (r) { res = r; });
        if (atLoad(ta, i) !== v) return { async: false, value: 'not-equal' };
        if (t === 0) return { async: false, value: 'timed-out' };
        var w = { buf: buf, byteIndex: taOffset.call(ta) + i * (tag === 'BigInt64Array' ? 8 : 4), resolve: res, done: false };
        listFor(w.buf, w.byteIndex, true).push(w);
        if (t !== Infinity) {
            if (setT) setT(function () { settle(w, 'timed-out'); }, t);
            else {
                var deadline = now() + t;
                var poll = function () { if (w.done) return; if (now() >= deadline) settle(w, 'timed-out'); else Pthen.call(Presolve.call(P), poll); };
                Pthen.call(Presolve.call(P), poll);
            }
        }
        return { async: true, value: promise };
    });
    method(At, 'notify', 3, function (ta, index, count) {
        var tag = validateWaitable(ta), i = accessIndex(ta, index), c;
        if (count === undefined) c = Infinity;
        else { c = +count; if (typeof count === 'symbol' || typeof count === 'bigint') c = Number(count); c = c !== c ? 0 : Math.max(Math.trunc(c), 0); }
        var buf = taBuffer.call(ta);
        if (!isShared(buf)) return 0;
        var n = nativeNotify(ta, i, c === Infinity ? undefined : c);
        var l = listFor(buf, taOffset.call(ta) + i * (tag === 'BigInt64Array' ? 8 : 4), false);
        while (l && l.length && n < c) { settle(l[0], 'ok'); n++; }
        return n;
    });
}
/* ---- Annex B legacy RegExp statics (RegExp.$1-$9, input, lastMatch...): receiver checks; no match tracking ---- */
var RegExpCtor = global.RegExp;
if (RegExpCtor && !O.prototype.hasOwnProperty.call(RegExpCtor, 'lastMatch')) {
    var legacyInput = '';
    var legacyGetter = function (name) {
        return nc('get ' + name, 0, function () {
            if (this !== RegExpCtor) throw TE('RegExp.' + name + ' getter called on an incompatible receiver');
            return name === 'input' || name === '$_' ? legacyInput : '';
        });
    };
    var legacySetter = function (name) {
        return nc('set ' + name, 1, function (v) {
            if (this !== RegExpCtor) throw TE('RegExp.' + name + ' setter called on an incompatible receiver');
            legacyInput = String(v);
        });
    };
    var legacy = function (name, settable) {
        defineProperty(RegExpCtor, name, { get: legacyGetter(name), set: settable ? legacySetter(name) : undefined, enumerable: false, configurable: true });
    };
    legacy('input', true); legacy('$_', true);
    ['lastMatch', '$&', 'lastParen', '$+', 'leftContext', '$`', 'rightContext', "$'"].forEach(function (n) { legacy(n, false); });
    for (var li = 1; li <= 9; li++) legacy('$' + li, false);
}

/* ---- ShadowRealm (realm_api.c makes and runs the realms) ---- */
var RealmAPI = global.__cyberRealm;
try { delete global.__cyberRealm; } catch (e) { }
if (RealmAPI && typeof global.ShadowRealm !== 'function') {
    var srSlots = new WeakMap(), FunctionProto = getPrototypeOf(function () { });
    var getWrapped = function (value) {
        if (isObject(value)) {
            if (!isCallable(value)) throw TE('ShadowRealm values must be primitives or callables');
            return wrapFunction(value);
        }
        return value;
    };
    var wrapFunction = function (target) {
        var wrapped = (function () {
            return (...args) => {
                var wargs = [];
                for (var i = 0; i < args.length; i++) wargs.push(getWrappedOther(args[i]));
                var r;
                try { r = Reflect.apply(target, undefined, wargs); }
                catch (e) { throw TE('wrapped function threw: ' + (e && e.message !== undefined ? e.message : String(e))); }
                return getWrapped(r);
            };
        })();
        /* CopyNameAndLength */
        var L = 0, name;
        try {
            if (O.prototype.hasOwnProperty.call(target, 'length')) {
                var tl = target.length;
                if (typeof tl === 'number') {
                    if (tl === Infinity) L = Infinity;
                    else if (tl === -Infinity || tl !== tl) L = 0;
                    else L = Math.max(Math.trunc(tl), 0);
                }
            }
            name = target.name;
        } catch (e) { throw TE('could not wrap the function'); }
        if (typeof name !== 'string') name = '';
        defineProperty(wrapped, 'length', { value: L, writable: false, enumerable: false, configurable: true });
        defineProperty(wrapped, 'name', { value: name, writable: false, enumerable: false, configurable: true });
        O.setPrototypeOf(wrapped, FunctionProto);
        return wrapped;
    };
    /* (values passed into the other realm: its own es_extras wraps callables there) */
    var getWrappedOther = function (value) {
        if (isObject(value)) {
            if (!isCallable(value)) throw TE('ShadowRealm values must be primitives or callables');
            return value;
        }
        return value;
    };
    var ShadowRealm = function ShadowRealm() {
        if (!new.target) throw TE("Constructor ShadowRealm requires 'new'");
        var p = new.target.prototype;
        var o = create(isObject(p) ? p : SRProto);
        srSlots.set(o, RealmAPI.create());
        return o;
    };
    var SRProto = ShadowRealm.prototype;
    defineProperty(ShadowRealm, 'prototype', { writable: false });
    method(SRProto, 'evaluate', 1, function (sourceText) {
        var g = srSlots.get(this);
        if (!isObject(this) || g === undefined) throw TE('not a ShadowRealm');
        if (typeof sourceText !== 'string') throw TE('sourceText must be a string');
        var r = RealmAPI.evaluate(g, sourceText);
        if ('syntaxError' in r) throw new SyntaxError(r.syntaxError);
        if ('error' in r) throw TE(r.error);
        return getWrapped(r.value);
    });
    method(SRProto, 'importValue', 2, function (specifier, exportName) {
        var g = srSlots.get(this);
        if (!isObject(this) || g === undefined) throw TE('not a ShadowRealm');
        var spec = String(specifier);
        if (typeof exportName !== 'string') throw TE('exportName must be a string');
        return new P(function (res, rej) {
            var r = RealmAPI.evaluate(g, 'import(' + JSON.stringify(spec) + ')');
            if (!('value' in r)) { rej(TE(r.error || r.syntaxError)); return; }
            Pthen.call(r.value, function (ns) {
                if (!O.prototype.hasOwnProperty.call(ns, exportName) && !(exportName in ns)) { rej(TE('module has no export ' + exportName)); return; }
                try { res(getWrapped(ns[exportName])); } catch (e) { rej(e); }
            }, function (e) { rej(TE('import failed: ' + (e && e.message))); });
        });
    });
    defineProperty(SRProto, Symbol.toStringTag, { value: 'ShadowRealm', writable: false, enumerable: false, configurable: true });
    data(global, 'ShadowRealm', ShadowRealm);
}
function flattenableIterable(v) {
    /* GetIterator(v, sync) */
    var m = getMethod(v, Symbol.iterator);
    if (m === undefined) throw TE('object is not iterable');
    var it = m.call(v);
    if (!isObject(it)) throw TE('iterator is not an object');
    return iterDirect(it);
}
})
