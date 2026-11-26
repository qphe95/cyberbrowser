/*
 * streams.js - the Streams Standard (https://streams.spec.whatwg.org/):
 * ReadableStream (default and byte streams, its readers and controllers,
 * tee, pipeTo / pipeThrough, async iteration, from), WritableStream,
 * TransformStream, and the queuing strategies.  Installed in each realm by
 * platform_api_install (browser/platform_api.c), called as fn(global,
 * window).  The abstract operations keep the spec's names; the internal
 * slots are symbol-keyed properties.  Promise methods are taken at setup,
 * so a page that patches Promise.prototype.then sees no difference.
 */
(function (global, win) {
'use strict';

/* ---- promises, as the spec's "a new promise" / "upon fulfillment" ---- */
var P = Promise, PThen = Promise.prototype.then, PResolve = Promise.resolve.bind(Promise), PReject = Promise.reject.bind(Promise);
function newPromise() {
    var r = { state: 'pending' };
    r.promise = new P(function (res, rej) {
        r.resolve = function (v) { if (r.state === 'pending') { r.state = 'fulfilled'; res(v); } };
        r.reject = function (e) { if (r.state === 'pending') { r.state = 'rejected'; rej(e); } };
    });
    return r;
}
function resolvedWith(v) { return new P(function (res) { res(v); }); }
function rejectedWith(e) { return new P(function (_, rej) { rej(e); }); }
/* (the spec's "upon" reactions make no promise of their own that could go unhandled: the one then() makes is marked handled) */
function quiet(r) { PThen.call(r, undefined, function () { }); return r; }
function uponPromise(p, onF, onR) { return quiet(PThen.call(p, onF, onR)); }
function uponFulfillment(p, f) { return quiet(PThen.call(p, f)); }
function uponRejection(p, f) { return quiet(PThen.call(p, undefined, f)); }
function transformPromiseWith(p, onF, onR) { return PThen.call(p, onF, onR); }
function setHandled(p) { PThen.call(p, undefined, function () { }); }
function queueMicrotask_(f) { PThen.call(resolvedWith(undefined), f); }
function TE(m) { return new TypeError(m); }
function RE(m) { return new RangeError(m); }
function DOMEx(m, n) { return new (global.DOMException || Error)(m, n); }

/* ---- WebIDL helpers ---- */
function isObject(x) { return (typeof x === 'object' && x !== null) || typeof x === 'function'; }
function callbackFn(f, what) {
    if (f === undefined) return undefined;
    if (typeof f !== 'function') throw TE(what + ' is not a function');
    return f;
}
function promiseCall(f, thisArg, args) {
    try { return resolvedWith(f.apply(thisArg, args)); } catch (e) { return rejectedWith(e); }
}
function toNumberHWM(v) {
    var n = Number(v);
    if (n !== n || n < 0) throw RE('Invalid highWaterMark');
    return n;
}
function enforceRangeULL(v, what) {
    var x = Number(v);
    if (x !== x || x === Infinity || x === -Infinity) throw TE(what + ' is not a finite number');
    x = Math.trunc(x);
    if (x < 0 || x > Number.MAX_SAFE_INTEGER) throw TE(what + ' is out of range');
    return x;
}
/* (WebIDL lengths: the required arguments only) */
var LENGTHS = { cancel: 0, getReader: 0, pipeThrough: 1, pipeTo: 1, read: -1, enqueue: 0, error: 0, abort: 0, write: 0, values: 0, close: 0, releaseLock: 0, tee: 0, terminate: 0 };
function defineMethods(proto, methods) {
    for (var k in methods) {
        var f = methods[k];
        if (LENGTHS[k] !== undefined && LENGTHS[k] >= 0) Object.defineProperty(f, 'length', { value: LENGTHS[k], configurable: true });
        Object.defineProperty(proto, k, { value: f, writable: true, enumerable: true, configurable: true });
    }
}
function defineGetters(proto, getters) {
    for (var k in getters) {
        Object.defineProperty(getters[k], 'name', { value: 'get ' + k, configurable: true });
        Object.defineProperty(proto, k, { get: getters[k], enumerable: true, configurable: true });
    }
}
function setTag(C, name) {
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
}
function nameFn(f, n, len) {
    Object.defineProperty(f, 'name', { value: n, configurable: true });
    if (len !== undefined) Object.defineProperty(f, 'length', { value: len, configurable: true });
    return f;
}
/* (the internal slots) */
var S = {};
['stream', 'state', 'storedError', 'reader', 'controller', 'disturbed', 'readRequests', 'readIntoRequests', 'closedPromise', 'queue',
 'queueTotalSize', 'started', 'closeRequested', 'pullAgain', 'pulling', 'strategySizeAlgorithm', 'strategyHWM', 'pullAlgorithm',
 'cancelAlgorithm', 'byobRequest', 'pendingPullIntos', 'autoAllocateChunkSize', 'view', 'writer', 'writeRequests', 'inFlightWriteRequest',
 'closeRequest', 'inFlightCloseRequest', 'pendingAbortRequest', 'backpressure', 'readyPromise', 'writeAlgorithm', 'closeAlgorithm',
 'abortAlgorithm', 'abortController', 'backpressureChangePromise', 'transformAlgorithm', 'flushAlgorithm', 'readable', 'writable',
 'finishPromise', 'hwm', 'size', 'preventCancel', 'detached', 'owning'].forEach(function (k) { S[k] = Symbol(k); });
function slot(o, k) { return o[S[k]]; }
function hasSlot(o, k) { return isObject(o) && Object.prototype.hasOwnProperty.call(o, S[k]); }
function mk(o, k, v) { Object.defineProperty(o, S[k], { value: v, writable: true, configurable: true }); }

/* ---- ArrayBuffer helpers ---- */
function isDetached(b) {
    if (typeof b.detached === 'boolean') return b.detached;
    try { new Uint8Array(b); return false; } catch (e) { return true; }
}
function transferArrayBuffer(b) {
    if (isDetached(b)) throw TE('ArrayBuffer is detached');
    if (typeof b.transfer === 'function') return b.transfer();
    if (typeof structuredClone === 'function') return structuredClone(b, { transfer: [b] });
    var c = b.slice(0);
    return c;
}
function canTransfer(b) { return !isDetached(b); }
function copyDataBlockBytes(dest, destOff, src, srcOff, n) { new Uint8Array(dest).set(new Uint8Array(src, srcOff, n), destOff); }
function cloneAsUint8Array(view) {
    var b = view.buffer.slice(view.byteOffset, view.byteOffset + view.byteLength);
    return new Uint8Array(b);
}
function viewCtorOf(v) {
    if (v instanceof DataView) return DataView;
    return v.constructor;
}
var VIEW_ELEM = new Map([[Int8Array, 1], [Uint8Array, 1], [Uint8ClampedArray, 1], [Int16Array, 2], [Uint16Array, 2], [Int32Array, 4], [Uint32Array, 4],
    [Float32Array, 4], [Float64Array, 8], [BigInt64Array, 8], [BigUint64Array, 8], [DataView, 1]]);
if (typeof Float16Array === 'function') VIEW_ELEM.set(Float16Array, 2);
function elemSize(C) { return VIEW_ELEM.get(C) || 1; }

/* ---- queue-with-sizes ---- */
function dequeueValue(c) {
    var q = slot(c, 'queue'), pair = q.shift();
    c[S.queueTotalSize] -= pair.size;
    if (c[S.queueTotalSize] < 0) c[S.queueTotalSize] = 0;
    return pair.value;
}
function enqueueValueWithSize(c, v, size) {
    size = Number(size);
    if (size !== size || size < 0 || size === Infinity) throw RE('Invalid size');
    slot(c, 'queue').push({ value: v, size: size });
    c[S.queueTotalSize] += size;
}
function peekQueueValue(c) { return slot(c, 'queue')[0].value; }
function resetQueue(c) { c[S.queue] = []; c[S.queueTotalSize] = 0; }

/* ---- strategies ---- */
function extractHighWaterMark(strategy, dflt) {
    if (strategy.highWaterMark === undefined) return dflt;
    return toNumberHWM(strategy.highWaterMark);
}
function extractSizeAlgorithm(strategy) {
    if (strategy.size === undefined) return function () { return 1; };
    var f = strategy.size;
    return function (chunk) { return f(chunk); };
}
function convertStrategy(s) {
    if (s === undefined || s === null) return {};
    if (!isObject(s)) throw TE('strategy must be an object');
    var hwm = s.highWaterMark, size = s.size;
    var out = {};
    if (hwm !== undefined) out.highWaterMark = toNumberHWM(hwm);
    if (size !== undefined) out.size = callbackFn(size, 'size');
    return out;
}

/* =================================================================== ReadableStream */
function ReadableStream(underlyingSource, strategy) {
    if (!new.target) throw TE("Constructor ReadableStream requires 'new'");
    if (underlyingSource === null) throw TE('underlyingSource must not be null');
    var src = underlyingSource === undefined ? {} : underlyingSource;
    if (!isObject(src)) throw TE('underlyingSource must be an object');
    var st = convertStrategy(strategy);
    var cancel = callbackFn(src.cancel, 'cancel'), pull = callbackFn(src.pull, 'pull'), start = callbackFn(src.start, 'start'), type = src.type;
    /* (an "owning" stream, the owning-streams proposal: a default one whose chunks it holds, enqueued with a transfer list) */
    if (type !== undefined) { type = String(type); if (type !== 'bytes' && type !== 'owning') throw TE("type must be 'bytes' or 'owning'"); }
    var autoAllocate = src.autoAllocateChunkSize;
    if (autoAllocate !== undefined) autoAllocate = enforceRangeULL(autoAllocate, 'autoAllocateChunkSize');
    initializeReadableStream(this);
    if (type === 'bytes') {
        if (st.size !== undefined) throw RE('The strategy for a byte stream cannot have a size function');
        var hwm = extractHighWaterMark(st, 0);
        setUpReadableByteStreamControllerFromUnderlyingSource(this, src, { start: start, pull: pull, cancel: cancel, autoAllocateChunkSize: autoAllocate }, hwm);
    } else {
        var size = extractSizeAlgorithm(st), hwm2 = extractHighWaterMark(st, 1);
        if (type === 'owning') mk(this, 'owning', true);
        setUpReadableStreamDefaultControllerFromUnderlyingSource(this, src, { start: start, pull: pull, cancel: cancel }, hwm2, size);
    }
}
function initializeReadableStream(s) {
    mk(s, 'state', 'readable'); mk(s, 'reader', undefined); mk(s, 'storedError', undefined); mk(s, 'disturbed', false); mk(s, 'controller', undefined);
}
function isReadableStream(x) { return hasSlot(x, 'state') && hasSlot(x, 'disturbed'); }
function isReadableStreamLocked(s) { return slot(s, 'reader') !== undefined; }
function createReadableStream(startAlgorithm, pullAlgorithm, cancelAlgorithm, hwm, sizeAlgorithm) {
    if (hwm === undefined) hwm = 1;
    if (sizeAlgorithm === undefined) sizeAlgorithm = function () { return 1; };
    var s = Object.create(ReadableStream.prototype);
    initializeReadableStream(s);
    var c = Object.create(ReadableStreamDefaultController.prototype);
    setUpReadableStreamDefaultController(s, c, startAlgorithm, pullAlgorithm, cancelAlgorithm, hwm, sizeAlgorithm);
    return s;
}
function createReadableByteStream(startAlgorithm, pullAlgorithm, cancelAlgorithm) {
    var s = Object.create(ReadableStream.prototype);
    initializeReadableStream(s);
    var c = Object.create(ReadableByteStreamController.prototype);
    setUpReadableByteStreamController(s, c, startAlgorithm, pullAlgorithm, cancelAlgorithm, 0, undefined);
    return s;
}
defineMethods(ReadableStream.prototype, {
    cancel: function cancel(reason) {
        if (!isReadableStream(this)) return rejectedWith(TE('Illegal invocation'));
        if (isReadableStreamLocked(this)) return rejectedWith(TE('Cannot cancel a locked stream'));
        return readableStreamCancel(this, reason);
    },
    getReader: function getReader(options) {
        if (!isReadableStream(this)) throw TE('Illegal invocation');
        var mode;
        if (options !== undefined && options !== null) {
            if (!isObject(options)) throw TE('options must be an object');
            mode = options.mode;
        }
        if (mode === undefined) return acquireReadableStreamDefaultReader(this);
        mode = String(mode);
        if (mode !== 'byob') throw TE("mode must be 'byob'");
        return acquireReadableStreamBYOBReader(this);
    },
    pipeThrough: function pipeThrough(transform, options) {
        if (!isReadableStream(this)) throw TE('Illegal invocation');
        if (!isObject(transform)) throw TE('transform must be an object');
        var readable = transform.readable;
        if (!isReadableStream(readable)) throw TE('transform.readable must be a ReadableStream');
        var writable = transform.writable;
        if (!isWritableStream(writable)) throw TE('transform.writable must be a WritableStream');
        var o = pipeOptions(options);
        if (isReadableStreamLocked(this)) throw TE('Cannot pipe a locked stream');
        if (isWritableStreamLocked(writable)) throw TE('Cannot pipe to a locked stream');
        var p = readableStreamPipeTo(this, writable, o.preventClose, o.preventAbort, o.preventCancel, o.signal);
        setHandled(p);
        return readable;
    },
    pipeTo: function pipeTo(destination, options) {
        if (!isReadableStream(this)) return rejectedWith(TE('Illegal invocation'));
        if (!isWritableStream(destination)) return rejectedWith(TE('destination must be a WritableStream'));
        var o;
        try { o = pipeOptions(options); } catch (e) { return rejectedWith(e); }
        if (isReadableStreamLocked(this)) return rejectedWith(TE('Cannot pipe a locked stream'));
        if (isWritableStreamLocked(destination)) return rejectedWith(TE('Cannot pipe to a locked stream'));
        return readableStreamPipeTo(this, destination, o.preventClose, o.preventAbort, o.preventCancel, o.signal);
    },
    tee: function tee() {
        if (!isReadableStream(this)) throw TE('Illegal invocation');
        return readableStreamTee(this, !!slot(this, 'owning'));
    },
    values: function values(options) {
        if (!isReadableStream(this)) throw TE('Illegal invocation');
        var preventCancel = false;
        if (options !== undefined && options !== null) {
            if (!isObject(options)) throw TE('options must be an object');
            preventCancel = !!options.preventCancel;
        }
        var reader = acquireReadableStreamDefaultReader(this);
        var it = Object.create(ReadableStreamAsyncIteratorPrototype);
        mk(it, 'reader', reader); mk(it, 'preventCancel', preventCancel); it[ONGOING] = undefined; it[ITER_DONE] = false;
        return it;
    }
});
Object.defineProperty(ReadableStream.prototype, Symbol.asyncIterator, { value: ReadableStream.prototype.values, writable: true, enumerable: false, configurable: true });
defineGetters(ReadableStream.prototype, {
    locked: function () { if (!isReadableStream(this)) throw TE('Illegal invocation'); return isReadableStreamLocked(this); }
});
Object.defineProperty(ReadableStream, 'from', { value: nameFn(function from(asyncIterable) { return readableStreamFromIterable(asyncIterable); }, 'from', 1), writable: true, enumerable: true, configurable: true });
setTag(ReadableStream, 'ReadableStream');
function pipeOptions(options) {
    var o = { preventAbort: false, preventCancel: false, preventClose: false, signal: undefined };
    if (options === undefined || options === null) return o;
    if (!isObject(options)) throw TE('options must be an object');
    o.preventAbort = !!options.preventAbort;
    o.preventCancel = !!options.preventCancel;
    o.preventClose = !!options.preventClose;
    var sig = options.signal;
    if (sig !== undefined) {
        if (!global.AbortSignal || !(sig instanceof global.AbortSignal)) throw TE('signal must be an AbortSignal');
        o.signal = sig;
    }
    return o;
}

/* ---- async iteration ---- */
var ONGOING = Symbol('ongoing'), ITER_DONE = Symbol('done');
var AsyncIteratorPrototype = Object.getPrototypeOf(Object.getPrototypeOf(async function* () { }).prototype);
var ReadableStreamAsyncIteratorPrototype = Object.create(AsyncIteratorPrototype);
function iterNext(it) {
    if (it[ITER_DONE]) return resolvedWith({ value: undefined, done: true });
    var reader = slot(it, 'reader');
    var pr = newPromise();
    readableStreamDefaultReaderRead(reader, {
        chunkSteps: function (chunk) { pr.resolve({ value: chunk, done: false }); },
        closeSteps: function () { readableStreamDefaultReaderRelease(reader); it[ITER_DONE] = true; pr.resolve({ value: undefined, done: true }); },
        errorSteps: function (e) { readableStreamDefaultReaderRelease(reader); it[ITER_DONE] = true; pr.reject(e); }
    });
    return pr.promise;
}
function iterReturn(it, value) {
    if (it[ITER_DONE]) return resolvedWith({ value: value, done: true });
    it[ITER_DONE] = true;
    var reader = slot(it, 'reader');
    if (!slot(it, 'preventCancel')) {
        var result = readableStreamReaderGenericCancel(reader, value);
        readableStreamDefaultReaderRelease(reader);
        return transformPromiseWith(result, function () { return { value: value, done: true }; });
    }
    readableStreamDefaultReaderRelease(reader);
    return resolvedWith({ value: value, done: true });
}
defineMethods(ReadableStreamAsyncIteratorPrototype, {
    next: function next() {
        var it = this;
        if (!hasSlot(it, 'preventCancel')) return rejectedWith(TE('Illegal invocation'));
        var nextSteps = function () { return iterNext(it); };
        it[ONGOING] = it[ONGOING] ? PThen.call(it[ONGOING], nextSteps, nextSteps) : nextSteps();
        return it[ONGOING];
    },
    return: function (value) {
        var it = this;
        if (!hasSlot(it, 'preventCancel')) return rejectedWith(TE('Illegal invocation'));
        var returnSteps = function () { return iterReturn(it, value); };
        it[ONGOING] = it[ONGOING] ? PThen.call(it[ONGOING], returnSteps, returnSteps) : returnSteps();
        return PThen.call(it[ONGOING], function () { return { value: value, done: true }; });
    }
});

/* ---- ReadableStream.from ---- */
function readableStreamFromIterable(asyncIterable) {
    var method = asyncIterable === null || asyncIterable === undefined ? undefined : asyncIterable[Symbol.asyncIterator];
    var iteratorRecord;
    if (method === undefined || method === null) {
        var syncMethod = asyncIterable === null || asyncIterable === undefined ? undefined : asyncIterable[Symbol.iterator];
        if (syncMethod === undefined || syncMethod === null) throw TE('ReadableStream.from: the argument is not iterable');
        if (typeof syncMethod !== 'function') throw TE('ReadableStream.from: Symbol.iterator is not a function');
        var syncIt = syncMethod.call(asyncIterable);
        if (!isObject(syncIt)) throw TE('iterator is not an object');
        var syncNext = syncIt.next;
        iteratorRecord = {
            iterator: syncIt,
            next: function () {
                var r = syncNext.call(syncIt);
                if (!isObject(r)) throw TE('iterator result is not an object');
                var done = !!r.done;
                return PThen.call(resolvedWith(r.value), function (v) { return { value: v, done: done }; });
            },
            ret: function (reason) {
                var rm = syncIt.return;
                if (rm === undefined || rm === null) return undefined;
                return rm.call(syncIt, reason);
            }
        };
    } else {
        if (typeof method !== 'function') throw TE('Symbol.asyncIterator is not a function');
        var it = method.call(asyncIterable);
        if (!isObject(it)) throw TE('iterator is not an object');
        var nextM = it.next;
        iteratorRecord = {
            iterator: it,
            next: function () { return nextM.call(it); },
            ret: function (reason) {
                var rm = it.return;
                if (rm === undefined || rm === null) return undefined;
                return rm.call(it, reason);
            }
        };
    }
    var stream;
    var pullAlgorithm = function () {
        var nextResult;
        try { nextResult = iteratorRecord.next(); } catch (e) { return rejectedWith(e); }
        var nextPromise = resolvedWith(nextResult);
        return transformPromiseWith(nextPromise, function (r) {
            if (!isObject(r)) throw TE('iterator result is not an object');
            if (r.done) readableStreamDefaultControllerClose(slot(stream, 'controller'));
            else readableStreamDefaultControllerEnqueue(slot(stream, 'controller'), r.value);
        });
    };
    var cancelAlgorithm = function (reason) {
        var returnResult;
        try {
            var rm = iteratorRecord.iterator.return;
            if (rm === undefined || rm === null) return resolvedWith(undefined);
            if (typeof rm !== 'function') return rejectedWith(TE('return is not a function'));
            returnResult = rm.call(iteratorRecord.iterator, reason);
        } catch (e) { return rejectedWith(e); }
        return transformPromiseWith(resolvedWith(returnResult), function (r) { if (!isObject(r)) throw TE('iterator result is not an object'); });
    };
    stream = createReadableStream(function () { }, pullAlgorithm, cancelAlgorithm, 0);
    return stream;
}

/* ---- readers ---- */
function ReadableStreamDefaultReader(stream) {
    if (!new.target) throw TE("Constructor ReadableStreamDefaultReader requires 'new'");
    if (!isReadableStream(stream)) throw TE('stream must be a ReadableStream');
    setUpReadableStreamDefaultReader(this, stream);
}
function ReadableStreamBYOBReader(stream) {
    if (!new.target) throw TE("Constructor ReadableStreamBYOBReader requires 'new'");
    if (!isReadableStream(stream)) throw TE('stream must be a ReadableStream');
    setUpReadableStreamBYOBReader(this, stream);
}
function isDefaultReader(x) { return hasSlot(x, 'readRequests'); }
function isBYOBReader(x) { return hasSlot(x, 'readIntoRequests'); }
function acquireReadableStreamDefaultReader(s) { var r = Object.create(ReadableStreamDefaultReader.prototype); setUpReadableStreamDefaultReader(r, s); return r; }
function acquireReadableStreamBYOBReader(s) { var r = Object.create(ReadableStreamBYOBReader.prototype); setUpReadableStreamBYOBReader(r, s); return r; }
function readableStreamReaderGenericInitialize(reader, stream) {
    mk(reader, 'stream', stream);
    stream[S.reader] = reader;
    var st = slot(stream, 'state');
    if (st === 'readable') mk(reader, 'closedPromise', newPromise());
    else if (st === 'closed') { var c = newPromise(); c.resolve(undefined); mk(reader, 'closedPromise', c); }
    else { var e = newPromise(); e.reject(slot(stream, 'storedError')); setHandled(e.promise); mk(reader, 'closedPromise', e); }
}
function setUpReadableStreamDefaultReader(reader, stream) {
    if (isReadableStreamLocked(stream)) throw TE('ReadableStream is locked');
    readableStreamReaderGenericInitialize(reader, stream);
    mk(reader, 'readRequests', []);
}
function setUpReadableStreamBYOBReader(reader, stream) {
    if (isReadableStreamLocked(stream)) throw TE('ReadableStream is locked');
    if (!isByteController(slot(stream, 'controller'))) throw TE('Cannot get a BYOB reader for a stream that is not a byte stream');
    readableStreamReaderGenericInitialize(reader, stream);
    mk(reader, 'readIntoRequests', []);
}
function readableStreamReaderGenericCancel(reader, reason) {
    return readableStreamCancel(slot(reader, 'stream'), reason);
}
function readableStreamReaderGenericRelease(reader) {
    var stream = slot(reader, 'stream'), cp = slot(reader, 'closedPromise');
    if (slot(stream, 'state') === 'readable') cp.reject(TE('Reader was released'));
    else { var n = newPromise(); n.reject(TE('Reader was released')); reader[S.closedPromise] = n; cp = n; }
    setHandled(reader[S.closedPromise].promise);
    var ctrl = slot(stream, 'controller');
    if (ctrl && ctrl[RELEASE]) ctrl[RELEASE]();
    stream[S.reader] = undefined;
    reader[S.stream] = undefined;
}
var RELEASE = Symbol('ReleaseSteps'), PULLSTEPS = Symbol('PullSteps'), CANCELSTEPS = Symbol('CancelSteps');
function readableStreamDefaultReaderRead(reader, req) {
    var stream = slot(reader, 'stream');
    stream[S.disturbed] = true;
    var st = slot(stream, 'state');
    if (st === 'closed') req.closeSteps();
    else if (st === 'errored') req.errorSteps(slot(stream, 'storedError'));
    else slot(stream, 'controller')[PULLSTEPS](req);
}
function readableStreamDefaultReaderRelease(reader) {
    readableStreamReaderGenericRelease(reader);
    readableStreamDefaultReaderErrorReadRequests(reader, TE('Reader was released'));
}
function readableStreamDefaultReaderErrorReadRequests(reader, e) {
    var rr = slot(reader, 'readRequests');
    reader[S.readRequests] = [];
    rr.forEach(function (r) { r.errorSteps(e); });
}
function readableStreamBYOBReaderRead(reader, view, min, req) {
    var stream = slot(reader, 'stream');
    stream[S.disturbed] = true;
    if (slot(stream, 'state') === 'errored') req.errorSteps(slot(stream, 'storedError'));
    else readableByteStreamControllerPullInto(slot(stream, 'controller'), view, min, req);
}
function readableStreamBYOBReaderRelease(reader) {
    readableStreamReaderGenericRelease(reader);
    readableStreamBYOBReaderErrorReadIntoRequests(reader, TE('Reader was released'));
}
function readableStreamBYOBReaderErrorReadIntoRequests(reader, e) {
    var rr = slot(reader, 'readIntoRequests');
    reader[S.readIntoRequests] = [];
    rr.forEach(function (r) { r.errorSteps(e); });
}
var readerGeneric = {
    closed: function () {
        if (!isDefaultReader(this) && !isBYOBReader(this)) return rejectedWith(TE('Illegal invocation'));
        return slot(this, 'closedPromise').promise;
    }
};
defineGetters(ReadableStreamDefaultReader.prototype, readerGeneric);
defineGetters(ReadableStreamBYOBReader.prototype, readerGeneric);
defineMethods(ReadableStreamDefaultReader.prototype, {
    cancel: function cancel(reason) {
        if (!isDefaultReader(this)) return rejectedWith(TE('Illegal invocation'));
        if (slot(this, 'stream') === undefined) return rejectedWith(TE('Reader is released'));
        return readableStreamReaderGenericCancel(this, reason);
    },
    read: function read() {
        if (!isDefaultReader(this)) return rejectedWith(TE('Illegal invocation'));
        if (slot(this, 'stream') === undefined) return rejectedWith(TE('Reader is released'));
        var pr = newPromise();
        readableStreamDefaultReaderRead(this, {
            chunkSteps: function (chunk) { pr.resolve({ value: chunk, done: false }); },
            closeSteps: function () { pr.resolve({ value: undefined, done: true }); },
            errorSteps: function (e) { pr.reject(e); }
        });
        return pr.promise;
    },
    releaseLock: function releaseLock() {
        if (!isDefaultReader(this)) throw TE('Illegal invocation');
        if (slot(this, 'stream') === undefined) return;
        readableStreamDefaultReaderRelease(this);
    }
});
defineMethods(ReadableStreamBYOBReader.prototype, {
    cancel: function cancel(reason) {
        if (!isBYOBReader(this)) return rejectedWith(TE('Illegal invocation'));
        if (slot(this, 'stream') === undefined) return rejectedWith(TE('Reader is released'));
        return readableStreamReaderGenericCancel(this, reason);
    },
    read: function read(view) {
        var options = arguments[1];
        if (!isBYOBReader(this)) return rejectedWith(TE('Illegal invocation'));
        if (!ArrayBuffer.isView(view)) return rejectedWith(TE('view must be an ArrayBufferView'));
        var min = 1;
        if (options !== undefined && options !== null) {
            if (!isObject(options)) return rejectedWith(TE('options must be an object'));
            if (options.min !== undefined) {
                try { min = enforceRangeULL(options.min, 'min'); } catch (e) { return rejectedWith(e); }
            }
        }
        if (view.byteLength === 0) return rejectedWith(TE('view must have non-zero byteLength'));
        if (view.buffer.byteLength === 0) return rejectedWith(TE("view's buffer must have non-zero byteLength"));
        if (isDetached(view.buffer)) return rejectedWith(TE("view's buffer is detached"));
        if (min === 0) return rejectedWith(TE('min must be greater than 0'));
        if (view instanceof DataView) { if (min > view.byteLength) return rejectedWith(RE('min must not be greater than the view length')); }
        else if (min > view.length) return rejectedWith(RE('min must not be greater than the view length'));
        if (slot(this, 'stream') === undefined) return rejectedWith(TE('Reader is released'));
        var pr = newPromise();
        readableStreamBYOBReaderRead(this, view, min, {
            chunkSteps: function (chunk) { pr.resolve({ value: chunk, done: false }); },
            closeSteps: function (chunk) { pr.resolve({ value: chunk, done: true }); },
            errorSteps: function (e) { pr.reject(e); }
        });
        return pr.promise;
    },
    releaseLock: function releaseLock() {
        if (!isBYOBReader(this)) throw TE('Illegal invocation');
        if (slot(this, 'stream') === undefined) return;
        readableStreamBYOBReaderRelease(this);
    }
});
setTag(ReadableStreamDefaultReader, 'ReadableStreamDefaultReader');
setTag(ReadableStreamBYOBReader, 'ReadableStreamBYOBReader');

/* ---- stream operations ---- */
function readableStreamCancel(stream, reason) {
    stream[S.disturbed] = true;
    var st = slot(stream, 'state');
    if (st === 'closed') return resolvedWith(undefined);
    if (st === 'errored') return rejectedWith(slot(stream, 'storedError'));
    readableStreamClose(stream);
    var reader = slot(stream, 'reader');
    if (reader !== undefined && isBYOBReader(reader)) {
        var rir = slot(reader, 'readIntoRequests');
        reader[S.readIntoRequests] = [];
        rir.forEach(function (r) { r.closeSteps(undefined); });
    }
    var sourceCancelPromise = slot(stream, 'controller')[CANCELSTEPS](reason);
    return transformPromiseWith(sourceCancelPromise, function () { return undefined; });
}
function readableStreamClose(stream) {
    stream[S.state] = 'closed';
    var reader = slot(stream, 'reader');
    if (reader === undefined) return;
    slot(reader, 'closedPromise').resolve(undefined);
    if (isDefaultReader(reader)) {
        var rr = slot(reader, 'readRequests');
        reader[S.readRequests] = [];
        rr.forEach(function (r) { r.closeSteps(); });
    }
}
function readableStreamError(stream, e) {
    stream[S.state] = 'errored';
    stream[S.storedError] = e;
    var reader = slot(stream, 'reader');
    if (reader === undefined) return;
    slot(reader, 'closedPromise').reject(e);
    setHandled(slot(reader, 'closedPromise').promise);
    if (isDefaultReader(reader)) readableStreamDefaultReaderErrorReadRequests(reader, e);
    else readableStreamBYOBReaderErrorReadIntoRequests(reader, e);
}
function readableStreamAddReadRequest(stream, req) { slot(slot(stream, 'reader'), 'readRequests').push(req); }
function readableStreamAddReadIntoRequest(stream, req) { slot(slot(stream, 'reader'), 'readIntoRequests').push(req); }
function readableStreamFulfillReadRequest(stream, chunk, done) {
    var reader = slot(stream, 'reader'), req = slot(reader, 'readRequests').shift();
    if (done) req.closeSteps(); else req.chunkSteps(chunk);
}
function readableStreamFulfillReadIntoRequest(stream, chunk, done) {
    var reader = slot(stream, 'reader'), req = slot(reader, 'readIntoRequests').shift();
    if (done) req.closeSteps(chunk); else req.chunkSteps(chunk);
}
function readableStreamGetNumReadRequests(stream) { return slot(slot(stream, 'reader'), 'readRequests').length; }
function readableStreamGetNumReadIntoRequests(stream) { return slot(slot(stream, 'reader'), 'readIntoRequests').length; }
function readableStreamHasDefaultReader(stream) { var r = slot(stream, 'reader'); return r !== undefined && isDefaultReader(r); }
function readableStreamHasBYOBReader(stream) { var r = slot(stream, 'reader'); return r !== undefined && isBYOBReader(r); }

/* =================================================================== default controller */
function ReadableStreamDefaultController() { throw TE('Illegal constructor'); }
function isDefaultController(x) { return hasSlot(x, 'strategySizeAlgorithm') && hasSlot(x, 'pullAlgorithm') && !hasSlot(x, 'pendingPullIntos'); }
defineGetters(ReadableStreamDefaultController.prototype, {
    desiredSize: function () { if (!isDefaultController(this)) throw TE('Illegal invocation'); return readableStreamDefaultControllerGetDesiredSize(this); }
});
defineMethods(ReadableStreamDefaultController.prototype, {
    close: function close() {
        if (!isDefaultController(this)) throw TE('Illegal invocation');
        if (!readableStreamDefaultControllerCanCloseOrEnqueue(this)) throw TE('The stream is not in a state that permits close');
        readableStreamDefaultControllerClose(this);
    },
    enqueue: function enqueue(chunk) {
        if (!isDefaultController(this)) throw TE('Illegal invocation');
        /* (options.transfer: an owning stream's chunk serialized with it, transferred; any other stream takes none) */
        var opts = arguments[1], tl;
        if (opts !== undefined && opts !== null) {
            if (!isObject(opts)) throw TE("Failed to execute 'enqueue': the options are not an object");
            tl = opts.transfer;
            if (tl !== undefined) {
                if (!isObject(tl) || typeof tl[Symbol.iterator] !== 'function') throw TE("Failed to execute 'enqueue': transfer is not a sequence");
                tl = Array.from(tl);
            }
        }
        if (!readableStreamDefaultControllerCanCloseOrEnqueue(this)) throw TE('The stream is not in a state that permits enqueue');
        var stream = slot(this, 'stream');
        if (stream && slot(stream, 'owning')) chunk = structuredClone(chunk, { transfer: tl || [] });
        else if (tl && tl.length) throw TE("Failed to execute 'enqueue': only an owning stream's chunks can be transferred");
        readableStreamDefaultControllerEnqueue(this, chunk);
    },
    error: function error(e) {
        if (!isDefaultController(this)) throw TE('Illegal invocation');
        readableStreamDefaultControllerError(this, e);
    }
});
setTag(ReadableStreamDefaultController, 'ReadableStreamDefaultController');
function setUpReadableStreamDefaultController(stream, c, startAlgorithm, pullAlgorithm, cancelAlgorithm, hwm, sizeAlgorithm) {
    mk(c, 'stream', stream);
    mk(c, 'queue', []); mk(c, 'queueTotalSize', 0);
    mk(c, 'started', false); mk(c, 'closeRequested', false); mk(c, 'pullAgain', false); mk(c, 'pulling', false);
    mk(c, 'strategySizeAlgorithm', sizeAlgorithm); mk(c, 'strategyHWM', hwm);
    mk(c, 'pullAlgorithm', pullAlgorithm); mk(c, 'cancelAlgorithm', cancelAlgorithm);
    stream[S.controller] = c;
    c[CANCELSTEPS] = function (reason) {
        resetQueue(c);
        var result = slot(c, 'cancelAlgorithm')(reason);
        readableStreamDefaultControllerClearAlgorithms(c);
        return result;
    };
    c[PULLSTEPS] = function (req) {
        var stream = slot(c, 'stream');
        if (slot(c, 'queue').length > 0) {
            var chunk = dequeueValue(c);
            if (slot(c, 'closeRequested') && slot(c, 'queue').length === 0) {
                readableStreamDefaultControllerClearAlgorithms(c);
                readableStreamClose(stream);
            } else readableStreamDefaultControllerCallPullIfNeeded(c);
            req.chunkSteps(chunk);
        } else {
            readableStreamAddReadRequest(stream, req);
            readableStreamDefaultControllerCallPullIfNeeded(c);
        }
    };
    c[RELEASE] = function () { };
    var startResult = startAlgorithm();
    var startPromise = resolvedWith(startResult);
    uponPromise(startPromise, function () {
        c[S.started] = true;
        readableStreamDefaultControllerCallPullIfNeeded(c);
    }, function (r) { readableStreamDefaultControllerError(c, r); });
}
function setUpReadableStreamDefaultControllerFromUnderlyingSource(stream, src, dict, hwm, sizeAlgorithm) {
    var c = Object.create(ReadableStreamDefaultController.prototype);
    var startAlgorithm = function () { return dict.start ? dict.start.call(src, c) : undefined; };
    var pullAlgorithm = dict.pull ? function () { return promiseCall(dict.pull, src, [c]); } : function () { return resolvedWith(undefined); };
    var cancelAlgorithm = dict.cancel ? function (r) { return promiseCall(dict.cancel, src, [r]); } : function () { return resolvedWith(undefined); };
    setUpReadableStreamDefaultController(stream, c, startAlgorithm, pullAlgorithm, cancelAlgorithm, hwm, sizeAlgorithm);
}
function readableStreamDefaultControllerCallPullIfNeeded(c) {
    if (!readableStreamDefaultControllerShouldCallPull(c)) return;
    if (slot(c, 'pulling')) { c[S.pullAgain] = true; return; }
    c[S.pulling] = true;
    var pullPromise = slot(c, 'pullAlgorithm')();
    uponPromise(pullPromise, function () {
        c[S.pulling] = false;
        if (slot(c, 'pullAgain')) { c[S.pullAgain] = false; readableStreamDefaultControllerCallPullIfNeeded(c); }
    }, function (e) { readableStreamDefaultControllerError(c, e); });
}
function readableStreamDefaultControllerShouldCallPull(c) {
    var stream = slot(c, 'stream');
    if (!readableStreamDefaultControllerCanCloseOrEnqueue(c)) return false;
    if (!slot(c, 'started')) return false;
    if (isReadableStreamLocked(stream) && readableStreamHasDefaultReader(stream) && readableStreamGetNumReadRequests(stream) > 0) return true;
    return readableStreamDefaultControllerGetDesiredSize(c) > 0;
}
function readableStreamDefaultControllerClearAlgorithms(c) {
    c[S.pullAlgorithm] = undefined; c[S.cancelAlgorithm] = undefined; c[S.strategySizeAlgorithm] = undefined;
}
function readableStreamDefaultControllerClose(c) {
    if (!readableStreamDefaultControllerCanCloseOrEnqueue(c)) return;
    var stream = slot(c, 'stream');
    c[S.closeRequested] = true;
    if (slot(c, 'queue').length === 0) {
        readableStreamDefaultControllerClearAlgorithms(c);
        readableStreamClose(stream);
    }
}
function readableStreamDefaultControllerEnqueue(c, chunk) {
    if (!readableStreamDefaultControllerCanCloseOrEnqueue(c)) return;
    var stream = slot(c, 'stream');
    if (isReadableStreamLocked(stream) && readableStreamHasDefaultReader(stream) && readableStreamGetNumReadRequests(stream) > 0) {
        readableStreamFulfillReadRequest(stream, chunk, false);
    } else {
        var size;
        try { size = slot(c, 'strategySizeAlgorithm')(chunk); }
        catch (e) { readableStreamDefaultControllerError(c, e); throw e; }
        try { enqueueValueWithSize(c, chunk, size); }
        catch (e2) { readableStreamDefaultControllerError(c, e2); throw e2; }
    }
    readableStreamDefaultControllerCallPullIfNeeded(c);
}
function readableStreamDefaultControllerError(c, e) {
    var stream = slot(c, 'stream');
    if (slot(stream, 'state') !== 'readable') return;
    resetQueue(c);
    readableStreamDefaultControllerClearAlgorithms(c);
    readableStreamError(stream, e);
}
function readableStreamDefaultControllerGetDesiredSize(c) {
    var st = slot(slot(c, 'stream'), 'state');
    if (st === 'errored') return null;
    if (st === 'closed') return 0;
    return slot(c, 'strategyHWM') - slot(c, 'queueTotalSize');
}
function readableStreamDefaultControllerHasBackpressure(c) { return !readableStreamDefaultControllerShouldCallPull(c); }
function readableStreamDefaultControllerCanCloseOrEnqueue(c) {
    return !slot(c, 'closeRequested') && slot(slot(c, 'stream'), 'state') === 'readable';
}

/* =================================================================== byte controller */
function ReadableByteStreamController() { throw TE('Illegal constructor'); }
function isByteController(x) { return hasSlot(x, 'pendingPullIntos'); }
function ReadableStreamBYOBRequest() { throw TE('Illegal constructor'); }
function isBYOBRequest(x) { return hasSlot(x, 'view') && hasSlot(x, 'controller'); }
defineGetters(ReadableByteStreamController.prototype, {
    byobRequest: function () { if (!isByteController(this)) throw TE('Illegal invocation'); return readableByteStreamControllerGetBYOBRequest(this); },
    desiredSize: function () { if (!isByteController(this)) throw TE('Illegal invocation'); return readableByteStreamControllerGetDesiredSize(this); }
});
defineMethods(ReadableByteStreamController.prototype, {
    close: function close() {
        if (!isByteController(this)) throw TE('Illegal invocation');
        if (slot(this, 'closeRequested')) throw TE('The stream is already closing');
        if (slot(slot(this, 'stream'), 'state') !== 'readable') throw TE('The stream is not readable');
        readableByteStreamControllerClose(this);
    },
    enqueue: function enqueue(chunk) {
        if (!isByteController(this)) throw TE('Illegal invocation');
        if (!ArrayBuffer.isView(chunk)) throw TE('chunk must be an ArrayBufferView');
        if (chunk.byteLength === 0) throw TE('chunk must have non-zero byteLength');
        if (chunk.buffer.byteLength === 0) throw TE("chunk's buffer must have non-zero byteLength");
        if (slot(this, 'closeRequested')) throw TE('The stream is closing');
        if (slot(slot(this, 'stream'), 'state') !== 'readable') throw TE('The stream is not readable');
        readableByteStreamControllerEnqueue(this, chunk);
    },
    error: function error(e) {
        if (!isByteController(this)) throw TE('Illegal invocation');
        readableByteStreamControllerError(this, e);
    }
});
setTag(ReadableByteStreamController, 'ReadableByteStreamController');
defineGetters(ReadableStreamBYOBRequest.prototype, {
    view: function () { if (!isBYOBRequest(this)) throw TE('Illegal invocation'); return slot(this, 'view'); }
});
defineMethods(ReadableStreamBYOBRequest.prototype, {
    respond: function respond(bytesWritten) {
        if (!isBYOBRequest(this)) throw TE('Illegal invocation');
        var n = enforceRangeULL(bytesWritten, 'bytesWritten');
        if (slot(this, 'controller') === undefined) throw TE('This BYOB request has been invalidated');
        if (isDetached(slot(this, 'view').buffer)) throw TE('The view buffer is detached');
        readableByteStreamControllerRespond(slot(this, 'controller'), n);
    },
    respondWithNewView: function respondWithNewView(view) {
        if (!isBYOBRequest(this)) throw TE('Illegal invocation');
        if (!ArrayBuffer.isView(view)) throw TE('view must be an ArrayBufferView');
        if (slot(this, 'controller') === undefined) throw TE('This BYOB request has been invalidated');
        if (isDetached(view.buffer)) throw TE('The view buffer is detached');
        readableByteStreamControllerRespondWithNewView(slot(this, 'controller'), view);
    }
});
setTag(ReadableStreamBYOBRequest, 'ReadableStreamBYOBRequest');
function setUpReadableByteStreamController(stream, c, startAlgorithm, pullAlgorithm, cancelAlgorithm, hwm, autoAllocateChunkSize) {
    mk(c, 'stream', stream);
    mk(c, 'pullAgain', false); mk(c, 'pulling', false); mk(c, 'byobRequest', null);
    mk(c, 'queue', []); mk(c, 'queueTotalSize', 0);
    mk(c, 'closeRequested', false); mk(c, 'started', false);
    mk(c, 'strategyHWM', hwm); mk(c, 'pullAlgorithm', pullAlgorithm); mk(c, 'cancelAlgorithm', cancelAlgorithm);
    mk(c, 'autoAllocateChunkSize', autoAllocateChunkSize); mk(c, 'pendingPullIntos', []);
    stream[S.controller] = c;
    c[CANCELSTEPS] = function (reason) {
        readableByteStreamControllerClearPendingPullIntos(c);
        resetQueue(c);
        var result = slot(c, 'cancelAlgorithm')(reason);
        readableByteStreamControllerClearAlgorithms(c);
        return result;
    };
    c[PULLSTEPS] = function (req) {
        var stream = slot(c, 'stream');
        if (slot(c, 'queueTotalSize') > 0) {
            readableByteStreamControllerFillReadRequestFromQueue(c, req);
            return;
        }
        var aacs = slot(c, 'autoAllocateChunkSize');
        if (aacs !== undefined) {
            var buffer;
            try { buffer = new ArrayBuffer(aacs); } catch (e) { req.errorSteps(e); return; }
            slot(c, 'pendingPullIntos').push({ buffer: buffer, bufferByteLength: aacs, byteOffset: 0, byteLength: aacs, bytesFilled: 0,
                minimumFill: 1, elementSize: 1, viewConstructor: Uint8Array, readerType: 'default' });
        }
        readableStreamAddReadRequest(stream, req);
        readableByteStreamControllerCallPullIfNeeded(c);
    };
    c[RELEASE] = function () {
        var ppi = slot(c, 'pendingPullIntos');
        if (ppi.length) {
            var first = ppi[0];
            first.readerType = 'none';
            c[S.pendingPullIntos] = [first];
        }
    };
    var startResult = startAlgorithm();
    uponPromise(resolvedWith(startResult), function () {
        c[S.started] = true;
        readableByteStreamControllerCallPullIfNeeded(c);
    }, function (r) { readableByteStreamControllerError(c, r); });
}
function setUpReadableByteStreamControllerFromUnderlyingSource(stream, src, dict, hwm) {
    var c = Object.create(ReadableByteStreamController.prototype);
    var startAlgorithm = function () { return dict.start ? dict.start.call(src, c) : undefined; };
    var pullAlgorithm = dict.pull ? function () { return promiseCall(dict.pull, src, [c]); } : function () { return resolvedWith(undefined); };
    var cancelAlgorithm = dict.cancel ? function (r) { return promiseCall(dict.cancel, src, [r]); } : function () { return resolvedWith(undefined); };
    var aacs = dict.autoAllocateChunkSize;
    if (aacs === 0) throw TE('autoAllocateChunkSize must be greater than 0');
    setUpReadableByteStreamController(stream, c, startAlgorithm, pullAlgorithm, cancelAlgorithm, hwm, aacs);
}
function readableByteStreamControllerGetBYOBRequest(c) {
    if (slot(c, 'byobRequest') === null && slot(c, 'pendingPullIntos').length > 0) {
        var first = slot(c, 'pendingPullIntos')[0];
        var view = new Uint8Array(first.buffer, first.byteOffset + first.bytesFilled, first.byteLength - first.bytesFilled);
        var req = Object.create(ReadableStreamBYOBRequest.prototype);
        mk(req, 'controller', c); mk(req, 'view', view);
        c[S.byobRequest] = req;
    }
    return slot(c, 'byobRequest');
}
function readableByteStreamControllerGetDesiredSize(c) {
    var st = slot(slot(c, 'stream'), 'state');
    if (st === 'errored') return null;
    if (st === 'closed') return 0;
    return slot(c, 'strategyHWM') - slot(c, 'queueTotalSize');
}
function readableByteStreamControllerCallPullIfNeeded(c) {
    if (!readableByteStreamControllerShouldCallPull(c)) return;
    if (slot(c, 'pulling')) { c[S.pullAgain] = true; return; }
    c[S.pulling] = true;
    var pullPromise = slot(c, 'pullAlgorithm')();
    uponPromise(pullPromise, function () {
        c[S.pulling] = false;
        if (slot(c, 'pullAgain')) { c[S.pullAgain] = false; readableByteStreamControllerCallPullIfNeeded(c); }
    }, function (e) { readableByteStreamControllerError(c, e); });
}
function readableByteStreamControllerShouldCallPull(c) {
    var stream = slot(c, 'stream');
    if (slot(stream, 'state') !== 'readable') return false;
    if (slot(c, 'closeRequested')) return false;
    if (!slot(c, 'started')) return false;
    if (readableStreamHasDefaultReader(stream) && readableStreamGetNumReadRequests(stream) > 0) return true;
    if (readableStreamHasBYOBReader(stream) && readableStreamGetNumReadIntoRequests(stream) > 0) return true;
    return readableByteStreamControllerGetDesiredSize(c) > 0;
}
function readableByteStreamControllerClearAlgorithms(c) { c[S.pullAlgorithm] = undefined; c[S.cancelAlgorithm] = undefined; }
function readableByteStreamControllerClearPendingPullIntos(c) {
    readableByteStreamControllerInvalidateBYOBRequest(c);
    c[S.pendingPullIntos] = [];
}
function readableByteStreamControllerInvalidateBYOBRequest(c) {
    var req = slot(c, 'byobRequest');
    if (req === null) return;
    req[S.controller] = undefined;
    req[S.view] = null;
    c[S.byobRequest] = null;
}
function readableByteStreamControllerClose(c) {
    var stream = slot(c, 'stream');
    if (slot(c, 'closeRequested') || slot(stream, 'state') !== 'readable') return;
    if (slot(c, 'queueTotalSize') > 0) { c[S.closeRequested] = true; return; }
    var ppi = slot(c, 'pendingPullIntos');
    if (ppi.length > 0) {
        var first = ppi[0];
        if (first.bytesFilled % first.elementSize !== 0) {
            var e = TE('Insufficient bytes to fill elements in the given buffer');
            readableByteStreamControllerError(c, e);
            throw e;
        }
    }
    readableByteStreamControllerClearAlgorithms(c);
    readableStreamClose(stream);
}
function readableByteStreamControllerEnqueue(c, chunk) {
    var stream = slot(c, 'stream');
    if (slot(c, 'closeRequested') || slot(stream, 'state') !== 'readable') return;
    var buffer = chunk.buffer, byteOffset = chunk.byteOffset, byteLength = chunk.byteLength;
    if (isDetached(buffer)) throw TE("chunk's buffer is detached");
    var transferredBuffer = transferArrayBuffer(buffer);
    var ppi = slot(c, 'pendingPullIntos');
    if (ppi.length > 0) {
        var first = ppi[0];
        if (isDetached(first.buffer)) throw TE("The BYOB request's buffer has been detached");
        readableByteStreamControllerInvalidateBYOBRequest(c);
        first.buffer = transferArrayBuffer(first.buffer);
        if (first.readerType === 'none') readableByteStreamControllerEnqueueDetachedPullIntoToQueue(c, first);
    }
    if (readableStreamHasDefaultReader(stream)) {
        readableByteStreamControllerProcessReadRequestsUsingQueue(c);
        if (readableStreamGetNumReadRequests(stream) === 0) {
            readableByteStreamControllerEnqueueChunkToQueue(c, transferredBuffer, byteOffset, byteLength);
        } else {
            if (slot(c, 'pendingPullIntos').length > 0) readableByteStreamControllerShiftPendingPullInto(c);
            var transferredView = new Uint8Array(transferredBuffer, byteOffset, byteLength);
            readableStreamFulfillReadRequest(stream, transferredView, false);
        }
    } else if (readableStreamHasBYOBReader(stream)) {
        readableByteStreamControllerEnqueueChunkToQueue(c, transferredBuffer, byteOffset, byteLength);
        readableByteStreamControllerProcessPullIntoDescriptorsUsingQueue(c);
    } else {
        readableByteStreamControllerEnqueueChunkToQueue(c, transferredBuffer, byteOffset, byteLength);
    }
    readableByteStreamControllerCallPullIfNeeded(c);
}
function readableByteStreamControllerEnqueueChunkToQueue(c, buffer, byteOffset, byteLength) {
    slot(c, 'queue').push({ buffer: buffer, byteOffset: byteOffset, byteLength: byteLength });
    c[S.queueTotalSize] += byteLength;
}
function readableByteStreamControllerEnqueueClonedChunkToQueue(c, buffer, byteOffset, byteLength) {
    var cloneResult;
    try { cloneResult = buffer.slice(byteOffset, byteOffset + byteLength); }
    catch (e) { readableByteStreamControllerError(c, e); throw e; }
    readableByteStreamControllerEnqueueChunkToQueue(c, cloneResult, 0, byteLength);
}
function readableByteStreamControllerEnqueueDetachedPullIntoToQueue(c, pullIntoDescriptor) {
    if (pullIntoDescriptor.bytesFilled > 0) {
        readableByteStreamControllerEnqueueClonedChunkToQueue(c, pullIntoDescriptor.buffer, pullIntoDescriptor.byteOffset, pullIntoDescriptor.bytesFilled);
    }
    readableByteStreamControllerShiftPendingPullInto(c);
}
function readableByteStreamControllerError(c, e) {
    var stream = slot(c, 'stream');
    if (slot(stream, 'state') !== 'readable') return;
    readableByteStreamControllerClearPendingPullIntos(c);
    resetQueue(c);
    readableByteStreamControllerClearAlgorithms(c);
    readableStreamError(stream, e);
}
function readableByteStreamControllerFillHeadPullIntoDescriptor(c, size, d) {
    d.bytesFilled += size;
}
function readableByteStreamControllerFillPullIntoDescriptorFromQueue(c, d) {
    var maxBytesToCopy = Math.min(slot(c, 'queueTotalSize'), d.byteLength - d.bytesFilled);
    var maxBytesFilled = d.bytesFilled + maxBytesToCopy;
    var totalBytesToCopyRemaining = maxBytesToCopy, ready = false;
    var remainderBytes = maxBytesFilled % d.elementSize;
    var maxAlignedBytes = maxBytesFilled - remainderBytes;
    if (maxAlignedBytes >= d.minimumFill) {
        totalBytesToCopyRemaining = maxAlignedBytes - d.bytesFilled;
        ready = true;
    }
    var queue = slot(c, 'queue');
    while (totalBytesToCopyRemaining > 0) {
        var head = queue[0];
        var bytesToCopy = Math.min(totalBytesToCopyRemaining, head.byteLength);
        var destStart = d.byteOffset + d.bytesFilled;
        copyDataBlockBytes(d.buffer, destStart, head.buffer, head.byteOffset, bytesToCopy);
        if (head.byteLength === bytesToCopy) queue.shift();
        else { head.byteOffset += bytesToCopy; head.byteLength -= bytesToCopy; }
        c[S.queueTotalSize] -= bytesToCopy;
        readableByteStreamControllerFillHeadPullIntoDescriptor(c, bytesToCopy, d);
        totalBytesToCopyRemaining -= bytesToCopy;
    }
    return ready;
}
function readableByteStreamControllerFillReadRequestFromQueue(c, req) {
    var entry = slot(c, 'queue').shift();
    c[S.queueTotalSize] -= entry.byteLength;
    readableByteStreamControllerHandleQueueDrain(c);
    var view = new Uint8Array(entry.buffer, entry.byteOffset, entry.byteLength);
    req.chunkSteps(view);
}
function readableByteStreamControllerHandleQueueDrain(c) {
    if (slot(c, 'queueTotalSize') === 0 && slot(c, 'closeRequested')) {
        readableByteStreamControllerClearAlgorithms(c);
        readableStreamClose(slot(c, 'stream'));
    } else readableByteStreamControllerCallPullIfNeeded(c);
}
function readableByteStreamControllerProcessPullIntoDescriptorsUsingQueue(c) {
    while (slot(c, 'pendingPullIntos').length > 0) {
        if (slot(c, 'queueTotalSize') === 0) return;
        var d = slot(c, 'pendingPullIntos')[0];
        if (readableByteStreamControllerFillPullIntoDescriptorFromQueue(c, d)) {
            readableByteStreamControllerShiftPendingPullInto(c);
            readableByteStreamControllerCommitPullIntoDescriptor(slot(c, 'stream'), d);
        }
    }
}
function readableByteStreamControllerProcessReadRequestsUsingQueue(c) {
    var reader = slot(slot(c, 'stream'), 'reader');
    while (slot(reader, 'readRequests').length > 0) {
        if (slot(c, 'queueTotalSize') === 0) return;
        var req = slot(reader, 'readRequests').shift();
        readableByteStreamControllerFillReadRequestFromQueue(c, req);
    }
}
function readableByteStreamControllerPullInto(c, view, min, req) {
    var stream = slot(c, 'stream');
    var elementSize = 1, ctor = DataView;
    if (!(view instanceof DataView)) { ctor = viewCtorOf(view); elementSize = elemSize(ctor); }
    var minimumFill = min * elementSize;
    var byteOffset = view.byteOffset, byteLength = view.byteLength;
    var bufferResult;
    try { bufferResult = transferArrayBuffer(view.buffer); } catch (e) { req.errorSteps(e); return; }
    var d = { buffer: bufferResult, bufferByteLength: bufferResult.byteLength, byteOffset: byteOffset, byteLength: byteLength,
              bytesFilled: 0, minimumFill: minimumFill, elementSize: elementSize, viewConstructor: ctor, readerType: 'byob' };
    if (slot(c, 'pendingPullIntos').length > 0) {
        slot(c, 'pendingPullIntos').push(d);
        readableStreamAddReadIntoRequest(stream, req);
        return;
    }
    if (slot(stream, 'state') === 'closed') {
        var emptyView = new ctor(d.buffer, d.byteOffset, 0);
        req.closeSteps(emptyView);
        return;
    }
    if (slot(c, 'queueTotalSize') > 0) {
        if (readableByteStreamControllerFillPullIntoDescriptorFromQueue(c, d)) {
            var filledView = readableByteStreamControllerConvertPullIntoDescriptor(d);
            readableByteStreamControllerHandleQueueDrain(c);
            req.chunkSteps(filledView);
            return;
        }
        if (slot(c, 'closeRequested')) {
            var e = TE('Insufficient bytes to fill elements in the given buffer');
            readableByteStreamControllerError(c, e);
            req.errorSteps(e);
            return;
        }
    }
    slot(c, 'pendingPullIntos').push(d);
    readableStreamAddReadIntoRequest(stream, req);
    readableByteStreamControllerCallPullIfNeeded(c);
}
function readableByteStreamControllerConvertPullIntoDescriptor(d) {
    var bytesFilled = d.bytesFilled, elementSize = d.elementSize;
    var buffer = transferArrayBuffer(d.buffer);
    var C = d.viewConstructor;
    return C === DataView ? new DataView(buffer, d.byteOffset, bytesFilled) : new C(buffer, d.byteOffset, bytesFilled / elementSize);
}
function readableByteStreamControllerCommitPullIntoDescriptor(stream, d) {
    var done = false;
    if (slot(stream, 'state') === 'closed') done = true;
    var filledView = readableByteStreamControllerConvertPullIntoDescriptor(d);
    if (d.readerType === 'default') readableStreamFulfillReadRequest(stream, filledView, done);
    else readableStreamFulfillReadIntoRequest(stream, filledView, done);
}
function readableByteStreamControllerShiftPendingPullInto(c) {
    var d = slot(c, 'pendingPullIntos').shift();
    return d;
}
function readableByteStreamControllerRespond(c, bytesWritten) {
    var first = slot(c, 'pendingPullIntos')[0];
    var state = slot(slot(c, 'stream'), 'state');
    if (state === 'closed') {
        if (bytesWritten !== 0) throw TE('bytesWritten must be 0 when calling respond() on a closed stream');
    } else {
        if (bytesWritten === 0) throw TE('bytesWritten must be greater than 0 when calling respond() on a readable stream');
        if (first.bytesFilled + bytesWritten > first.byteLength) throw RE('bytesWritten out of range');
    }
    first.buffer = transferArrayBuffer(first.buffer);
    readableByteStreamControllerRespondInternal(c, bytesWritten);
}
function readableByteStreamControllerRespondInClosedState(c, first) {
    if (first.readerType === 'none') readableByteStreamControllerShiftPendingPullInto(c);
    var stream = slot(c, 'stream');
    if (readableStreamHasBYOBReader(stream)) {
        while (readableStreamGetNumReadIntoRequests(stream) > 0) {
            var d = readableByteStreamControllerShiftPendingPullInto(c);
            readableByteStreamControllerCommitPullIntoDescriptor(stream, d);
        }
    }
}
function readableByteStreamControllerRespondInReadableState(c, bytesWritten, d) {
    readableByteStreamControllerFillHeadPullIntoDescriptor(c, bytesWritten, d);
    if (d.readerType === 'none') {
        readableByteStreamControllerEnqueueDetachedPullIntoToQueue(c, d);
        readableByteStreamControllerProcessPullIntoDescriptorsUsingQueue(c);
        return;
    }
    if (d.bytesFilled < d.minimumFill) return;
    readableByteStreamControllerShiftPendingPullInto(c);
    var remainderSize = d.bytesFilled % d.elementSize;
    if (remainderSize > 0) {
        var end = d.byteOffset + d.bytesFilled;
        readableByteStreamControllerEnqueueClonedChunkToQueue(c, d.buffer, end - remainderSize, remainderSize);
    }
    d.bytesFilled -= remainderSize;
    readableByteStreamControllerCommitPullIntoDescriptor(slot(c, 'stream'), d);
    readableByteStreamControllerProcessPullIntoDescriptorsUsingQueue(c);
}
function readableByteStreamControllerRespondInternal(c, bytesWritten) {
    var first = slot(c, 'pendingPullIntos')[0];
    readableByteStreamControllerInvalidateBYOBRequest(c);
    var state = slot(slot(c, 'stream'), 'state');
    if (state === 'closed') readableByteStreamControllerRespondInClosedState(c, first);
    else readableByteStreamControllerRespondInReadableState(c, bytesWritten, first);
    readableByteStreamControllerCallPullIfNeeded(c);
}
function readableByteStreamControllerRespondWithNewView(c, view) {
    var first = slot(c, 'pendingPullIntos')[0];
    var state = slot(slot(c, 'stream'), 'state');
    if (state === 'closed') { if (view.byteLength !== 0) throw TE('The view length must be 0 when calling respondWithNewView() on a closed stream'); }
    else if (view.byteLength === 0) throw TE('The view length must be greater than 0 when calling respondWithNewView() on a readable stream');
    if (first.byteOffset + first.bytesFilled !== view.byteOffset) throw RE('The region specified by view does not match byobRequest');
    if (first.bufferByteLength !== view.buffer.byteLength) throw RE('The buffer of view has different capacity than byobRequest');
    if (first.bytesFilled + view.byteLength > first.byteLength) throw RE('The region specified by view is larger than byobRequest');
    var viewByteLength = view.byteLength;
    first.buffer = transferArrayBuffer(view.buffer);
    readableByteStreamControllerRespondInternal(c, viewByteLength);
}

/* ---- tee ---- */
function readableStreamTee(stream, cloneForBranch2) {
    if (isByteController(slot(stream, 'controller'))) return readableByteStreamTee(stream);
    return readableStreamDefaultTee(stream, cloneForBranch2);
}
function readableStreamDefaultTee(stream, cloneForBranch2) {
    var reader = acquireReadableStreamDefaultReader(stream);
    var reading = false, readAgain = false, canceled1 = false, canceled2 = false, reason1, reason2, branch1, branch2;
    var cancelPromise = newPromise();
    var pullAlgorithm = function () {
        if (reading) { readAgain = true; return resolvedWith(undefined); }
        reading = true;
        readableStreamDefaultReaderRead(reader, {
            chunkSteps: function (chunk) {
                queueMicrotask_(function () {
                    readAgain = false;
                    var chunk1 = chunk, chunk2 = chunk;
                    if (!canceled2 && cloneForBranch2) {
                        try { chunk2 = structuredClone(chunk); }
                        catch (e) {
                            readableStreamDefaultControllerError(slot(branch1, 'controller'), e);
                            readableStreamDefaultControllerError(slot(branch2, 'controller'), e);
                            cancelPromise.resolve(readableStreamCancel(stream, e));
                            return;
                        }
                    }
                    if (!canceled1) readableStreamDefaultControllerEnqueue(slot(branch1, 'controller'), chunk1);
                    if (!canceled2) readableStreamDefaultControllerEnqueue(slot(branch2, 'controller'), chunk2);
                    reading = false;
                    if (readAgain) pullAlgorithm();
                });
            },
            closeSteps: function () {
                reading = false;
                if (!canceled1) readableStreamDefaultControllerClose(slot(branch1, 'controller'));
                if (!canceled2) readableStreamDefaultControllerClose(slot(branch2, 'controller'));
                if (!canceled1 || !canceled2) cancelPromise.resolve(undefined);
            },
            errorSteps: function () { reading = false; }
        });
        return resolvedWith(undefined);
    };
    var cancel1Algorithm = function (reason) {
        canceled1 = true; reason1 = reason;
        if (canceled2) cancelPromise.resolve(readableStreamCancel(stream, [reason1, reason2]));
        return cancelPromise.promise;
    };
    var cancel2Algorithm = function (reason) {
        canceled2 = true; reason2 = reason;
        if (canceled1) cancelPromise.resolve(readableStreamCancel(stream, [reason1, reason2]));
        return cancelPromise.promise;
    };
    var startAlgorithm = function () { };
    branch1 = createReadableStream(startAlgorithm, pullAlgorithm, cancel1Algorithm);
    branch2 = createReadableStream(startAlgorithm, pullAlgorithm, cancel2Algorithm);
    uponRejection(slot(reader, 'closedPromise').promise, function (r) {
        readableStreamDefaultControllerError(slot(branch1, 'controller'), r);
        readableStreamDefaultControllerError(slot(branch2, 'controller'), r);
        if (!canceled1 || !canceled2) cancelPromise.resolve(undefined);
    });
    return [branch1, branch2];
}
function readableByteStreamTee(stream) {
    var reader = acquireReadableStreamDefaultReader(stream);
    var reading = false, readAgainForBranch1 = false, readAgainForBranch2 = false, canceled1 = false, canceled2 = false;
    var reason1, reason2, branch1, branch2;
    var cancelPromise = newPromise();
    var forwardReaderError = function (thisReader) {
        uponRejection(slot(thisReader, 'closedPromise').promise, function (r) {
            if (thisReader !== reader) return;
            readableByteStreamControllerError(slot(branch1, 'controller'), r);
            readableByteStreamControllerError(slot(branch2, 'controller'), r);
            if (!canceled1 || !canceled2) cancelPromise.resolve(undefined);
        });
    };
    var pullWithDefaultReader = function () {
        if (isBYOBReader(reader)) {
            readableStreamBYOBReaderRelease(reader);
            reader = acquireReadableStreamDefaultReader(stream);
            forwardReaderError(reader);
        }
        readableStreamDefaultReaderRead(reader, {
            chunkSteps: function (chunk) {
                queueMicrotask_(function () {
                    readAgainForBranch1 = false; readAgainForBranch2 = false;
                    var chunk1 = chunk, chunk2 = chunk;
                    if (!canceled1 && !canceled2) {
                        try { chunk2 = cloneAsUint8Array(chunk); }
                        catch (e) {
                            readableByteStreamControllerError(slot(branch1, 'controller'), e);
                            readableByteStreamControllerError(slot(branch2, 'controller'), e);
                            cancelPromise.resolve(readableStreamCancel(stream, e));
                            return;
                        }
                    }
                    if (!canceled1) readableByteStreamControllerEnqueue(slot(branch1, 'controller'), chunk1);
                    if (!canceled2) readableByteStreamControllerEnqueue(slot(branch2, 'controller'), chunk2);
                    reading = false;
                    if (readAgainForBranch1) pull1Algorithm();
                    else if (readAgainForBranch2) pull2Algorithm();
                });
            },
            closeSteps: function () {
                reading = false;
                if (!canceled1) readableByteStreamControllerClose(slot(branch1, 'controller'));
                if (!canceled2) readableByteStreamControllerClose(slot(branch2, 'controller'));
                if (slot(slot(branch1, 'controller'), 'pendingPullIntos').length > 0) readableByteStreamControllerRespond(slot(branch1, 'controller'), 0);
                if (slot(slot(branch2, 'controller'), 'pendingPullIntos').length > 0) readableByteStreamControllerRespond(slot(branch2, 'controller'), 0);
                if (!canceled1 || !canceled2) cancelPromise.resolve(undefined);
            },
            errorSteps: function () { reading = false; }
        });
    };
    var pullWithBYOBReader = function (view, forBranch2) {
        if (isDefaultReader(reader)) {
            readableStreamDefaultReaderRelease(reader);
            reader = acquireReadableStreamBYOBReader(stream);
            forwardReaderError(reader);
        }
        var byobBranch = forBranch2 ? branch2 : branch1, otherBranch = forBranch2 ? branch1 : branch2;
        readableStreamBYOBReaderRead(reader, view, 1, {
            chunkSteps: function (chunk) {
                queueMicrotask_(function () {
                    readAgainForBranch1 = false; readAgainForBranch2 = false;
                    var byobCanceled = forBranch2 ? canceled2 : canceled1, otherCanceled = forBranch2 ? canceled1 : canceled2;
                    if (!otherCanceled) {
                        var clonedChunk;
                        try { clonedChunk = cloneAsUint8Array(chunk); }
                        catch (e) {
                            readableByteStreamControllerError(slot(byobBranch, 'controller'), e);
                            readableByteStreamControllerError(slot(otherBranch, 'controller'), e);
                            cancelPromise.resolve(readableStreamCancel(stream, e));
                            return;
                        }
                        if (!byobCanceled) readableByteStreamControllerRespondWithNewView(slot(byobBranch, 'controller'), chunk);
                        readableByteStreamControllerEnqueue(slot(otherBranch, 'controller'), clonedChunk);
                    } else if (!byobCanceled) readableByteStreamControllerRespondWithNewView(slot(byobBranch, 'controller'), chunk);
                    reading = false;
                    if (readAgainForBranch1) pull1Algorithm();
                    else if (readAgainForBranch2) pull2Algorithm();
                });
            },
            closeSteps: function (chunk) {
                reading = false;
                var byobCanceled = forBranch2 ? canceled2 : canceled1, otherCanceled = forBranch2 ? canceled1 : canceled2;
                if (!byobCanceled) readableByteStreamControllerClose(slot(byobBranch, 'controller'));
                if (!otherCanceled) readableByteStreamControllerClose(slot(otherBranch, 'controller'));
                if (chunk !== undefined) {
                    if (!byobCanceled) readableByteStreamControllerRespondWithNewView(slot(byobBranch, 'controller'), chunk);
                    if (!otherCanceled && slot(slot(otherBranch, 'controller'), 'pendingPullIntos').length > 0) readableByteStreamControllerRespond(slot(otherBranch, 'controller'), 0);
                }
                if (!byobCanceled || !otherCanceled) cancelPromise.resolve(undefined);
            },
            errorSteps: function () { reading = false; }
        });
    };
    var pull1Algorithm = function () {
        if (reading) { readAgainForBranch1 = true; return resolvedWith(undefined); }
        reading = true;
        var byobRequest = readableByteStreamControllerGetBYOBRequest(slot(branch1, 'controller'));
        if (byobRequest === null) pullWithDefaultReader();
        else pullWithBYOBReader(slot(byobRequest, 'view'), false);
        return resolvedWith(undefined);
    };
    var pull2Algorithm = function () {
        if (reading) { readAgainForBranch2 = true; return resolvedWith(undefined); }
        reading = true;
        var byobRequest = readableByteStreamControllerGetBYOBRequest(slot(branch2, 'controller'));
        if (byobRequest === null) pullWithDefaultReader();
        else pullWithBYOBReader(slot(byobRequest, 'view'), true);
        return resolvedWith(undefined);
    };
    var cancel1Algorithm = function (reason) {
        canceled1 = true; reason1 = reason;
        if (canceled2) cancelPromise.resolve(readableStreamCancel(stream, [reason1, reason2]));
        return cancelPromise.promise;
    };
    var cancel2Algorithm = function (reason) {
        canceled2 = true; reason2 = reason;
        if (canceled1) cancelPromise.resolve(readableStreamCancel(stream, [reason1, reason2]));
        return cancelPromise.promise;
    };
    var startAlgorithm = function () { };
    branch1 = createReadableByteStream(startAlgorithm, pull1Algorithm, cancel1Algorithm);
    branch2 = createReadableByteStream(startAlgorithm, pull2Algorithm, cancel2Algorithm);
    forwardReaderError(reader);
    return [branch1, branch2];
}

/* ---- pipeTo ---- */
function readableStreamPipeTo(source, dest, preventClose, preventAbort, preventCancel, signal) {
    var reader = acquireReadableStreamDefaultReader(source);
    var writer = acquireWritableStreamDefaultWriter(dest);
    source[S.disturbed] = true;
    var shuttingDown = false, currentWrite = resolvedWith(undefined);
    var promise = newPromise();
    var abortAlgorithm;
    if (signal !== undefined) {
        abortAlgorithm = function () {
            var error = signal.reason;
            var actions = [];
            if (!preventAbort) actions.push(function () {
                if (slot(dest, 'state') === 'writable') return writableStreamAbort(dest, error);
                return resolvedWith(undefined);
            });
            if (!preventCancel) actions.push(function () {
                if (slot(source, 'state') === 'readable') return readableStreamCancel(source, error);
                return resolvedWith(undefined);
            });
            shutdownWithAnAction(function () { return P.all(actions.map(function (a) { return a(); })); }, true, error);
        };
        if (signal.aborted) { abortAlgorithm(); return promise.promise; }
        signal.addEventListener('abort', abortAlgorithm);
    }
    function pipeLoop() {
        return new P(function (resolveLoop, rejectLoop) {
            function next(done) {
                if (done) resolveLoop();
                else uponPromise(pipeStep(), next, rejectLoop);
            }
            next(false);
        });
    }
    function pipeStep() {
        if (shuttingDown) return resolvedWith(true);
        return transformPromiseWith(slot(writer, 'readyPromise').promise, function () {
            return new P(function (resolveRead, rejectRead) {
                readableStreamDefaultReaderRead(reader, {
                    chunkSteps: function (chunk) {
                        currentWrite = transformPromiseWith(writableStreamDefaultWriterWrite(writer, chunk), undefined, function () { });
                        resolveRead(false);
                    },
                    closeSteps: function () { resolveRead(true); },
                    errorSteps: rejectRead
                });
            });
        });
    }
    isOrBecomesErrored(source, slot(reader, 'closedPromise').promise, function (storedError) {
        if (!preventAbort) shutdownWithAnAction(function () { return writableStreamAbort(dest, storedError); }, true, storedError);
        else shutdown(true, storedError);
    });
    isOrBecomesErrored(dest, slot(writer, 'closedPromise').promise, function (storedError) {
        if (!preventCancel) shutdownWithAnAction(function () { return readableStreamCancel(source, storedError); }, true, storedError);
        else shutdown(true, storedError);
    });
    isOrBecomesClosed(source, slot(reader, 'closedPromise').promise, function () {
        if (!preventClose) shutdownWithAnAction(function () { return writableStreamDefaultWriterCloseWithErrorPropagation(writer); });
        else shutdown();
    });
    if (writableStreamCloseQueuedOrInFlight(dest) || slot(dest, 'state') === 'closed') {
        var destClosed = TE('the destination writable stream closed before all data could be piped to it');
        if (!preventCancel) shutdownWithAnAction(function () { return readableStreamCancel(source, destClosed); }, true, destClosed);
        else shutdown(true, destClosed);
    }
    setHandled(pipeLoop());
    function waitForWritesToFinish() {
        var oldCurrentWrite = currentWrite;
        return transformPromiseWith(currentWrite, function () { return oldCurrentWrite !== currentWrite ? waitForWritesToFinish() : undefined; });
    }
    function isOrBecomesErrored(stream, p, action) {
        if (slot(stream, 'state') === 'errored') action(slot(stream, 'storedError'));
        else uponRejection(p, action);
    }
    function isOrBecomesClosed(stream, p, action) {
        if (slot(stream, 'state') === 'closed') action();
        else uponFulfillment(p, action);
    }
    function shutdownWithAnAction(action, originalIsError, originalError) {
        if (shuttingDown) return;
        shuttingDown = true;
        if (slot(dest, 'state') === 'writable' && !writableStreamCloseQueuedOrInFlight(dest)) uponFulfillment(waitForWritesToFinish(), doTheRest);
        else doTheRest();
        function doTheRest() {
            uponPromise(action(), function () { finalize(originalIsError, originalError); }, function (newError) { finalize(true, newError); });
        }
    }
    function shutdown(isError, error) {
        if (shuttingDown) return;
        shuttingDown = true;
        if (slot(dest, 'state') === 'writable' && !writableStreamCloseQueuedOrInFlight(dest)) uponFulfillment(waitForWritesToFinish(), function () { finalize(isError, error); });
        else finalize(isError, error);
    }
    function finalize(isError, error) {
        writableStreamDefaultWriterRelease(writer);
        readableStreamDefaultReaderRelease(reader);
        if (signal !== undefined) signal.removeEventListener('abort', abortAlgorithm);
        if (isError) promise.reject(error);
        else promise.resolve(undefined);
    }
    return promise.promise;
}

/* =================================================================== WritableStream */
function WritableStream(underlyingSink, strategy) {
    if (!new.target) throw TE("Constructor WritableStream requires 'new'");
    if (underlyingSink === null) throw TE('underlyingSink must not be null');
    var sink = underlyingSink === undefined ? {} : underlyingSink;
    if (!isObject(sink)) throw TE('underlyingSink must be an object');
    var st = convertStrategy(strategy);
    var abort = callbackFn(sink.abort, 'abort'), close = callbackFn(sink.close, 'close'), start = callbackFn(sink.start, 'start'),
        type = sink.type, write = callbackFn(sink.write, 'write');
    if (type !== undefined) throw RE('Invalid type is specified');
    initializeWritableStream(this);
    var size = extractSizeAlgorithm(st), hwm = extractHighWaterMark(st, 1);
    setUpWritableStreamDefaultControllerFromUnderlyingSink(this, sink, { abort: abort, close: close, start: start, write: write }, hwm, size);
}
function initializeWritableStream(s) {
    mk(s, 'state', 'writable'); mk(s, 'storedError', undefined); mk(s, 'writer', undefined); mk(s, 'controller', undefined);
    mk(s, 'inFlightWriteRequest', undefined); mk(s, 'closeRequest', undefined); mk(s, 'inFlightCloseRequest', undefined);
    mk(s, 'pendingAbortRequest', undefined); mk(s, 'writeRequests', []); mk(s, 'backpressure', false);
}
function isWritableStream(x) { return hasSlot(x, 'writeRequests') && hasSlot(x, 'state'); }
function isWritableStreamLocked(s) { return slot(s, 'writer') !== undefined; }
function createWritableStream(startAlgorithm, writeAlgorithm, closeAlgorithm, abortAlgorithm, hwm, sizeAlgorithm) {
    if (hwm === undefined) hwm = 1;
    if (sizeAlgorithm === undefined) sizeAlgorithm = function () { return 1; };
    var s = Object.create(WritableStream.prototype);
    initializeWritableStream(s);
    var c = Object.create(WritableStreamDefaultController.prototype);
    setUpWritableStreamDefaultController(s, c, startAlgorithm, writeAlgorithm, closeAlgorithm, abortAlgorithm, hwm, sizeAlgorithm);
    return s;
}
defineMethods(WritableStream.prototype, {
    abort: function abort(reason) {
        if (!isWritableStream(this)) return rejectedWith(TE('Illegal invocation'));
        if (isWritableStreamLocked(this)) return rejectedWith(TE('Cannot abort a locked stream'));
        return writableStreamAbort(this, reason);
    },
    close: function close() {
        if (!isWritableStream(this)) return rejectedWith(TE('Illegal invocation'));
        if (isWritableStreamLocked(this)) return rejectedWith(TE('Cannot close a locked stream'));
        if (writableStreamCloseQueuedOrInFlight(this)) return rejectedWith(TE('Cannot close an already-closing stream'));
        return writableStreamClose(this);
    },
    getWriter: function getWriter() {
        if (!isWritableStream(this)) throw TE('Illegal invocation');
        return acquireWritableStreamDefaultWriter(this);
    }
});
defineGetters(WritableStream.prototype, {
    locked: function () { if (!isWritableStream(this)) throw TE('Illegal invocation'); return isWritableStreamLocked(this); }
});
setTag(WritableStream, 'WritableStream');
function writableStreamAbort(stream, reason) {
    var st = slot(stream, 'state');
    if (st === 'closed' || st === 'errored') return resolvedWith(undefined);
    var c = slot(stream, 'controller');
    c[S.abortController] && c[S.abortController].abort(reason);
    st = slot(stream, 'state');
    if (st === 'closed' || st === 'errored') return resolvedWith(undefined);
    var par = slot(stream, 'pendingAbortRequest');
    if (par !== undefined) return par.promise.promise;
    var wasAlreadyErroring = false;
    if (st === 'erroring') { wasAlreadyErroring = true; reason = undefined; }
    var promise = newPromise();
    stream[S.pendingAbortRequest] = { promise: promise, reason: reason, wasAlreadyErroring: wasAlreadyErroring };
    if (!wasAlreadyErroring) writableStreamStartErroring(stream, reason);
    return promise.promise;
}
function writableStreamClose(stream) {
    var st = slot(stream, 'state');
    if (st === 'closed' || st === 'errored') return rejectedWith(TE('The stream is not in the writable state and cannot be closed'));
    var promise = newPromise();
    stream[S.closeRequest] = promise;
    var writer = slot(stream, 'writer');
    if (writer !== undefined && slot(stream, 'backpressure') && st === 'writable') slot(writer, 'readyPromise').resolve(undefined);
    writableStreamDefaultControllerClose(slot(stream, 'controller'));
    return promise.promise;
}
function writableStreamAddWriteRequest(stream) {
    var promise = newPromise();
    slot(stream, 'writeRequests').push(promise);
    return promise.promise;
}
function writableStreamDealWithRejection(stream, error) {
    if (slot(stream, 'state') === 'writable') { writableStreamStartErroring(stream, error); return; }
    writableStreamFinishErroring(stream);
}
function writableStreamStartErroring(stream, reason) {
    var c = slot(stream, 'controller');
    stream[S.state] = 'erroring';
    stream[S.storedError] = reason;
    var writer = slot(stream, 'writer');
    if (writer !== undefined) writableStreamDefaultWriterEnsureReadyPromiseRejected(writer, reason);
    if (!writableStreamHasOperationMarkedInFlight(stream) && slot(c, 'started')) writableStreamFinishErroring(stream);
}
function writableStreamFinishErroring(stream) {
    stream[S.state] = 'errored';
    slot(stream, 'controller')[ERRORSTEPS]();
    var storedError = slot(stream, 'storedError');
    var wr = slot(stream, 'writeRequests');
    stream[S.writeRequests] = [];
    wr.forEach(function (r) { r.reject(storedError); });
    var abortRequest = slot(stream, 'pendingAbortRequest');
    if (abortRequest === undefined) { writableStreamRejectCloseAndClosedPromiseIfNeeded(stream); return; }
    stream[S.pendingAbortRequest] = undefined;
    if (abortRequest.wasAlreadyErroring) {
        abortRequest.promise.reject(storedError);
        writableStreamRejectCloseAndClosedPromiseIfNeeded(stream);
        return;
    }
    var promise = slot(stream, 'controller')[ABORTSTEPS](abortRequest.reason);
    uponPromise(promise, function () {
        abortRequest.promise.resolve(undefined);
        writableStreamRejectCloseAndClosedPromiseIfNeeded(stream);
    }, function (reason) {
        abortRequest.promise.reject(reason);
        writableStreamRejectCloseAndClosedPromiseIfNeeded(stream);
    });
}
function writableStreamFinishInFlightWrite(stream) {
    slot(stream, 'inFlightWriteRequest').resolve(undefined);
    stream[S.inFlightWriteRequest] = undefined;
}
function writableStreamFinishInFlightWriteWithError(stream, error) {
    slot(stream, 'inFlightWriteRequest').reject(error);
    stream[S.inFlightWriteRequest] = undefined;
    writableStreamDealWithRejection(stream, error);
}
function writableStreamFinishInFlightClose(stream) {
    slot(stream, 'inFlightCloseRequest').resolve(undefined);
    stream[S.inFlightCloseRequest] = undefined;
    var st = slot(stream, 'state');
    if (st === 'erroring') {
        stream[S.storedError] = undefined;
        var par = slot(stream, 'pendingAbortRequest');
        if (par !== undefined) { par.promise.resolve(undefined); stream[S.pendingAbortRequest] = undefined; }
    }
    stream[S.state] = 'closed';
    var writer = slot(stream, 'writer');
    if (writer !== undefined) slot(writer, 'closedPromise').resolve(undefined);
}
function writableStreamFinishInFlightCloseWithError(stream, error) {
    slot(stream, 'inFlightCloseRequest').reject(error);
    stream[S.inFlightCloseRequest] = undefined;
    var par = slot(stream, 'pendingAbortRequest');
    if (par !== undefined) { par.promise.reject(error); stream[S.pendingAbortRequest] = undefined; }
    writableStreamDealWithRejection(stream, error);
}
function writableStreamCloseQueuedOrInFlight(stream) {
    return slot(stream, 'closeRequest') !== undefined || slot(stream, 'inFlightCloseRequest') !== undefined;
}
function writableStreamHasOperationMarkedInFlight(stream) {
    return slot(stream, 'inFlightWriteRequest') !== undefined || slot(stream, 'inFlightCloseRequest') !== undefined;
}
function writableStreamMarkCloseRequestInFlight(stream) {
    stream[S.inFlightCloseRequest] = slot(stream, 'closeRequest');
    stream[S.closeRequest] = undefined;
}
function writableStreamMarkFirstWriteRequestInFlight(stream) {
    stream[S.inFlightWriteRequest] = slot(stream, 'writeRequests').shift();
}
function writableStreamRejectCloseAndClosedPromiseIfNeeded(stream) {
    var cr = slot(stream, 'closeRequest');
    if (cr !== undefined) { cr.reject(slot(stream, 'storedError')); stream[S.closeRequest] = undefined; }
    var writer = slot(stream, 'writer');
    if (writer !== undefined) {
        slot(writer, 'closedPromise').reject(slot(stream, 'storedError'));
        setHandled(slot(writer, 'closedPromise').promise);
    }
}
function writableStreamUpdateBackpressure(stream, backpressure) {
    var writer = slot(stream, 'writer');
    if (writer !== undefined && backpressure !== slot(stream, 'backpressure')) {
        if (backpressure) writer[S.readyPromise] = newPromise();
        else slot(writer, 'readyPromise').resolve(undefined);
    }
    stream[S.backpressure] = backpressure;
}

/* ---- writer ---- */
function WritableStreamDefaultWriter(stream) {
    if (!new.target) throw TE("Constructor WritableStreamDefaultWriter requires 'new'");
    if (!isWritableStream(stream)) throw TE('stream must be a WritableStream');
    setUpWritableStreamDefaultWriter(this, stream);
}
function isWriter(x) { return hasSlot(x, 'readyPromise'); }
function acquireWritableStreamDefaultWriter(stream) { var w = Object.create(WritableStreamDefaultWriter.prototype); setUpWritableStreamDefaultWriter(w, stream); return w; }
function setUpWritableStreamDefaultWriter(writer, stream) {
    if (isWritableStreamLocked(stream)) throw TE('WritableStream is locked');
    mk(writer, 'stream', stream);
    stream[S.writer] = writer;
    var st = slot(stream, 'state');
    var ready = newPromise(), closed = newPromise();
    if (st === 'writable') {
        if (!writableStreamCloseQueuedOrInFlight(stream) && slot(stream, 'backpressure')) { }
        else ready.resolve(undefined);
    } else if (st === 'erroring') {
        ready.reject(slot(stream, 'storedError'));
        setHandled(ready.promise);
    } else if (st === 'closed') {
        ready.resolve(undefined);
        closed.resolve(undefined);
    } else {
        var e = slot(stream, 'storedError');
        ready.reject(e); setHandled(ready.promise);
        closed.reject(e); setHandled(closed.promise);
    }
    mk(writer, 'readyPromise', ready);
    mk(writer, 'closedPromise', closed);
}
defineGetters(WritableStreamDefaultWriter.prototype, {
    closed: function () { if (!isWriter(this)) return rejectedWith(TE('Illegal invocation')); return slot(this, 'closedPromise').promise; },
    desiredSize: function () {
        if (!isWriter(this)) throw TE('Illegal invocation');
        if (slot(this, 'stream') === undefined) throw TE('Writer is released');
        return writableStreamDefaultWriterGetDesiredSize(this);
    },
    ready: function () { if (!isWriter(this)) return rejectedWith(TE('Illegal invocation')); return slot(this, 'readyPromise').promise; }
});
defineMethods(WritableStreamDefaultWriter.prototype, {
    abort: function abort(reason) {
        if (!isWriter(this)) return rejectedWith(TE('Illegal invocation'));
        if (slot(this, 'stream') === undefined) return rejectedWith(TE('Writer is released'));
        return writableStreamAbort(slot(this, 'stream'), reason);
    },
    close: function close() {
        if (!isWriter(this)) return rejectedWith(TE('Illegal invocation'));
        var stream = slot(this, 'stream');
        if (stream === undefined) return rejectedWith(TE('Writer is released'));
        if (writableStreamCloseQueuedOrInFlight(stream)) return rejectedWith(TE('Cannot close an already-closing stream'));
        return writableStreamClose(stream);
    },
    releaseLock: function releaseLock() {
        if (!isWriter(this)) throw TE('Illegal invocation');
        if (slot(this, 'stream') === undefined) return;
        writableStreamDefaultWriterRelease(this);
    },
    write: function write(chunk) {
        if (!isWriter(this)) return rejectedWith(TE('Illegal invocation'));
        if (slot(this, 'stream') === undefined) return rejectedWith(TE('Writer is released'));
        return writableStreamDefaultWriterWrite(this, chunk);
    }
});
setTag(WritableStreamDefaultWriter, 'WritableStreamDefaultWriter');
function writableStreamDefaultWriterCloseWithErrorPropagation(writer) {
    var stream = slot(writer, 'stream'), st = slot(stream, 'state');
    if (writableStreamCloseQueuedOrInFlight(stream) || st === 'closed') return resolvedWith(undefined);
    if (st === 'errored') return rejectedWith(slot(stream, 'storedError'));
    return writableStreamClose(stream);
}
function writableStreamDefaultWriterEnsureClosedPromiseRejected(writer, error) {
    var cp = slot(writer, 'closedPromise');
    if (cp.state === 'pending') cp.reject(error);
    else { var n = newPromise(); n.reject(error); writer[S.closedPromise] = n; }
    setHandled(slot(writer, 'closedPromise').promise);
}
function writableStreamDefaultWriterEnsureReadyPromiseRejected(writer, error) {
    var rp = slot(writer, 'readyPromise');
    if (rp.state === 'pending') rp.reject(error);
    else { var n = newPromise(); n.reject(error); writer[S.readyPromise] = n; }
    setHandled(slot(writer, 'readyPromise').promise);
}
function writableStreamDefaultWriterGetDesiredSize(writer) {
    var stream = slot(writer, 'stream'), st = slot(stream, 'state');
    if (st === 'errored' || st === 'erroring') return null;
    if (st === 'closed') return 0;
    return writableStreamDefaultControllerGetDesiredSize(slot(stream, 'controller'));
}
function writableStreamDefaultWriterRelease(writer) {
    var stream = slot(writer, 'stream');
    var releasedError = TE('Writer was released and can no longer be used to monitor the stream\'s closedness');
    writableStreamDefaultWriterEnsureReadyPromiseRejected(writer, releasedError);
    writableStreamDefaultWriterEnsureClosedPromiseRejected(writer, releasedError);
    stream[S.writer] = undefined;
    writer[S.stream] = undefined;
}
function writableStreamDefaultWriterWrite(writer, chunk) {
    var stream = slot(writer, 'stream'), c = slot(stream, 'controller');
    var chunkSize = writableStreamDefaultControllerGetChunkSize(c, chunk);
    if (stream !== slot(writer, 'stream')) return rejectedWith(TE('Writer was released'));
    var st = slot(stream, 'state');
    if (st === 'errored') return rejectedWith(slot(stream, 'storedError'));
    if (writableStreamCloseQueuedOrInFlight(stream) || st === 'closed') return rejectedWith(TE('The stream is closing or closed and cannot be written to'));
    if (st === 'erroring') return rejectedWith(slot(stream, 'storedError'));
    var promise = writableStreamAddWriteRequest(stream);
    writableStreamDefaultControllerWrite(c, chunk, chunkSize);
    return promise;
}

/* ---- writable controller ---- */
var ERRORSTEPS = Symbol('ErrorSteps'), ABORTSTEPS = Symbol('AbortSteps'), CLOSE_SENTINEL = {};
function WritableStreamDefaultController() { throw TE('Illegal constructor'); }
function isWritableController(x) { return hasSlot(x, 'writeAlgorithm'); }
defineGetters(WritableStreamDefaultController.prototype, {
    signal: function () { if (!isWritableController(this)) throw TE('Illegal invocation'); return slot(this, 'abortController').signal; }
});
defineMethods(WritableStreamDefaultController.prototype, {
    error: function error(e) {
        if (!isWritableController(this)) throw TE('Illegal invocation');
        if (slot(slot(this, 'stream'), 'state') !== 'writable') return;
        writableStreamDefaultControllerError(this, e);
    }
});
setTag(WritableStreamDefaultController, 'WritableStreamDefaultController');
function setUpWritableStreamDefaultController(stream, c, startAlgorithm, writeAlgorithm, closeAlgorithm, abortAlgorithm, hwm, sizeAlgorithm) {
    mk(c, 'stream', stream);
    stream[S.controller] = c;
    mk(c, 'queue', []); mk(c, 'queueTotalSize', 0);
    mk(c, 'abortController', typeof global.AbortController === 'function' ? new global.AbortController() : { signal: undefined, abort: function () { } });
    mk(c, 'started', false);
    mk(c, 'strategySizeAlgorithm', sizeAlgorithm); mk(c, 'strategyHWM', hwm);
    mk(c, 'writeAlgorithm', writeAlgorithm); mk(c, 'closeAlgorithm', closeAlgorithm); mk(c, 'abortAlgorithm', abortAlgorithm);
    c[ERRORSTEPS] = function () { resetQueue(c); };
    c[ABORTSTEPS] = function (reason) {
        var result = slot(c, 'abortAlgorithm')(reason);
        writableStreamDefaultControllerClearAlgorithms(c);
        return result;
    };
    var backpressure = writableStreamDefaultControllerGetBackpressure(c);
    writableStreamUpdateBackpressure(stream, backpressure);
    var startResult = startAlgorithm();
    uponPromise(resolvedWith(startResult), function () {
        c[S.started] = true;
        writableStreamDefaultControllerAdvanceQueueIfNeeded(c);
    }, function (r) {
        c[S.started] = true;
        writableStreamDealWithRejection(stream, r);
    });
}
function setUpWritableStreamDefaultControllerFromUnderlyingSink(stream, sink, dict, hwm, sizeAlgorithm) {
    var c = Object.create(WritableStreamDefaultController.prototype);
    var startAlgorithm = function () { return dict.start ? dict.start.call(sink, c) : undefined; };
    var writeAlgorithm = dict.write ? function (chunk) { return promiseCall(dict.write, sink, [chunk, c]); } : function () { return resolvedWith(undefined); };
    var closeAlgorithm = dict.close ? function () { return promiseCall(dict.close, sink, []); } : function () { return resolvedWith(undefined); };
    var abortAlgorithm = dict.abort ? function (r) { return promiseCall(dict.abort, sink, [r]); } : function () { return resolvedWith(undefined); };
    setUpWritableStreamDefaultController(stream, c, startAlgorithm, writeAlgorithm, closeAlgorithm, abortAlgorithm, hwm, sizeAlgorithm);
}
function writableStreamDefaultControllerAdvanceQueueIfNeeded(c) {
    var stream = slot(c, 'stream');
    if (!slot(c, 'started')) return;
    if (slot(stream, 'inFlightWriteRequest') !== undefined) return;
    var st = slot(stream, 'state');
    if (st === 'erroring') { writableStreamFinishErroring(stream); return; }
    if (slot(c, 'queue').length === 0) return;
    var value = peekQueueValue(c);
    if (value === CLOSE_SENTINEL) writableStreamDefaultControllerProcessClose(c);
    else writableStreamDefaultControllerProcessWrite(c, value);
}
function writableStreamDefaultControllerClearAlgorithms(c) {
    c[S.writeAlgorithm] = undefined; c[S.closeAlgorithm] = undefined; c[S.abortAlgorithm] = undefined; c[S.strategySizeAlgorithm] = undefined;
}
function writableStreamDefaultControllerClose(c) {
    enqueueValueWithSize(c, CLOSE_SENTINEL, 0);
    writableStreamDefaultControllerAdvanceQueueIfNeeded(c);
}
function writableStreamDefaultControllerError(c, error) {
    var stream = slot(c, 'stream');
    writableStreamDefaultControllerClearAlgorithms(c);
    writableStreamStartErroring(stream, error);
}
function writableStreamDefaultControllerErrorIfNeeded(c, error) {
    if (slot(slot(c, 'stream'), 'state') === 'writable') writableStreamDefaultControllerError(c, error);
}
function writableStreamDefaultControllerGetBackpressure(c) { return writableStreamDefaultControllerGetDesiredSize(c) <= 0; }
function writableStreamDefaultControllerGetChunkSize(c, chunk) {
    var f = slot(c, 'strategySizeAlgorithm');
    if (f === undefined) return 1;
    try { return f(chunk); }
    catch (e) { writableStreamDefaultControllerErrorIfNeeded(c, e); return 1; }
}
function writableStreamDefaultControllerGetDesiredSize(c) { return slot(c, 'strategyHWM') - slot(c, 'queueTotalSize'); }
function writableStreamDefaultControllerProcessClose(c) {
    var stream = slot(c, 'stream');
    writableStreamMarkCloseRequestInFlight(stream);
    dequeueValue(c);
    var sinkClosePromise = slot(c, 'closeAlgorithm')();
    writableStreamDefaultControllerClearAlgorithms(c);
    uponPromise(sinkClosePromise, function () { writableStreamFinishInFlightClose(stream); },
        function (r) { writableStreamFinishInFlightCloseWithError(stream, r); });
}
function writableStreamDefaultControllerProcessWrite(c, chunk) {
    var stream = slot(c, 'stream');
    writableStreamMarkFirstWriteRequestInFlight(stream);
    var sinkWritePromise = slot(c, 'writeAlgorithm')(chunk);
    uponPromise(sinkWritePromise, function () {
        writableStreamFinishInFlightWrite(stream);
        var st = slot(stream, 'state');
        dequeueValue(c);
        if (!writableStreamCloseQueuedOrInFlight(stream) && st === 'writable') {
            writableStreamUpdateBackpressure(stream, writableStreamDefaultControllerGetBackpressure(c));
        }
        writableStreamDefaultControllerAdvanceQueueIfNeeded(c);
    }, function (reason) {
        if (slot(stream, 'state') === 'writable') writableStreamDefaultControllerClearAlgorithms(c);
        writableStreamFinishInFlightWriteWithError(stream, reason);
    });
}
function writableStreamDefaultControllerWrite(c, chunk, chunkSize) {
    try { enqueueValueWithSize(c, chunk, chunkSize); }
    catch (e) { writableStreamDefaultControllerErrorIfNeeded(c, e); return; }
    var stream = slot(c, 'stream');
    if (!writableStreamCloseQueuedOrInFlight(stream) && slot(stream, 'state') === 'writable') {
        writableStreamUpdateBackpressure(stream, writableStreamDefaultControllerGetBackpressure(c));
    }
    writableStreamDefaultControllerAdvanceQueueIfNeeded(c);
}

/* =================================================================== TransformStream */
function TransformStream(transformer, writableStrategy, readableStrategy) {
    if (!new.target) throw TE("Constructor TransformStream requires 'new'");
    if (transformer === null) transformer = null;
    var tr = transformer === undefined || transformer === null ? {} : transformer;
    if (transformer !== undefined && transformer !== null && !isObject(transformer)) throw TE('transformer must be an object');
    var ws = convertStrategy(writableStrategy), rs = convertStrategy(readableStrategy);
    var cancel = callbackFn(tr.cancel, 'cancel'), flush = callbackFn(tr.flush, 'flush'), readableType = tr.readableType,
        start = callbackFn(tr.start, 'start'), transform = callbackFn(tr.transform, 'transform'), writableType = tr.writableType;
    if (readableType !== undefined) throw RE('Invalid readableType specified');
    if (writableType !== undefined) throw RE('Invalid writableType specified');
    var readableHWM = extractHighWaterMark(rs, 0), readableSize = extractSizeAlgorithm(rs);
    var writableHWM = extractHighWaterMark(ws, 1), writableSize = extractSizeAlgorithm(ws);
    var startPromise = newPromise();
    initializeTransformStream(this, startPromise.promise, writableHWM, writableSize, readableHWM, readableSize);
    setUpTransformStreamDefaultControllerFromTransformer(this, tr, { cancel: cancel, flush: flush, start: start, transform: transform });
    if (start) startPromise.resolve(start.call(tr, slot(this, 'controller')));
    else startPromise.resolve(undefined);
}
function isTransformStream(x) { return hasSlot(x, 'backpressureChangePromise'); }
function initializeTransformStream(stream, startPromise, writableHWM, writableSize, readableHWM, readableSize) {
    var startAlgorithm = function () { return startPromise; };
    var writeAlgorithm = function (chunk) { return transformStreamDefaultSinkWriteAlgorithm(stream, chunk); };
    var abortAlgorithm = function (reason) { return transformStreamDefaultSinkAbortAlgorithm(stream, reason); };
    var closeAlgorithm = function () { return transformStreamDefaultSinkCloseAlgorithm(stream); };
    mk(stream, 'writable', createWritableStream(startAlgorithm, writeAlgorithm, closeAlgorithm, abortAlgorithm, writableHWM, writableSize));
    var pullAlgorithm = function () { return transformStreamDefaultSourcePullAlgorithm(stream); };
    var cancelAlgorithm = function (reason) { return transformStreamDefaultSourceCancelAlgorithm(stream, reason); };
    mk(stream, 'readable', createReadableStream(startAlgorithm, pullAlgorithm, cancelAlgorithm, readableHWM, readableSize));
    mk(stream, 'backpressure', undefined);
    mk(stream, 'backpressureChangePromise', undefined);
    transformStreamSetBackpressure(stream, true);
    mk(stream, 'controller', undefined);
}
defineGetters(TransformStream.prototype, {
    readable: function () { if (!isTransformStream(this)) throw TE('Illegal invocation'); return slot(this, 'readable'); },
    writable: function () { if (!isTransformStream(this)) throw TE('Illegal invocation'); return slot(this, 'writable'); }
});
setTag(TransformStream, 'TransformStream');
function transformStreamError(stream, e) {
    readableStreamDefaultControllerError(slot(slot(stream, 'readable'), 'controller'), e);
    transformStreamErrorWritableAndUnblockWrite(stream, e);
}
function transformStreamErrorWritableAndUnblockWrite(stream, e) {
    transformStreamDefaultControllerClearAlgorithms(slot(stream, 'controller'));
    writableStreamDefaultControllerErrorIfNeeded(slot(slot(stream, 'writable'), 'controller'), e);
    transformStreamUnblockWrite(stream);
}
function transformStreamUnblockWrite(stream) {
    if (slot(stream, 'backpressure')) transformStreamSetBackpressure(stream, false);
}
function transformStreamSetBackpressure(stream, backpressure) {
    var bcp = slot(stream, 'backpressureChangePromise');
    if (bcp !== undefined) bcp.resolve(undefined);
    stream[S.backpressureChangePromise] = newPromise();
    stream[S.backpressure] = backpressure;
}
function TransformStreamDefaultController() { throw TE('Illegal constructor'); }
function isTransformController(x) { return hasSlot(x, 'transformAlgorithm'); }
defineGetters(TransformStreamDefaultController.prototype, {
    desiredSize: function () {
        if (!isTransformController(this)) throw TE('Illegal invocation');
        var readableController = slot(slot(slot(this, 'stream'), 'readable'), 'controller');
        return readableStreamDefaultControllerGetDesiredSize(readableController);
    }
});
defineMethods(TransformStreamDefaultController.prototype, {
    enqueue: function enqueue(chunk) {
        if (!isTransformController(this)) throw TE('Illegal invocation');
        transformStreamDefaultControllerEnqueue(this, chunk);
    },
    error: function error(reason) {
        if (!isTransformController(this)) throw TE('Illegal invocation');
        transformStreamError(slot(this, 'stream'), reason);
    },
    terminate: function terminate() {
        if (!isTransformController(this)) throw TE('Illegal invocation');
        transformStreamDefaultControllerTerminate(this);
    }
});
setTag(TransformStreamDefaultController, 'TransformStreamDefaultController');
function setUpTransformStreamDefaultController(stream, c, transformAlgorithm, flushAlgorithm, cancelAlgorithm) {
    mk(c, 'stream', stream);
    stream[S.controller] = c;
    mk(c, 'transformAlgorithm', transformAlgorithm); mk(c, 'flushAlgorithm', flushAlgorithm); mk(c, 'cancelAlgorithm', cancelAlgorithm);
    mk(c, 'finishPromise', undefined);
}
function setUpTransformStreamDefaultControllerFromTransformer(stream, tr, dict) {
    var c = Object.create(TransformStreamDefaultController.prototype);
    var transformAlgorithm = dict.transform
        ? function (chunk) { return promiseCall(dict.transform, tr, [chunk, c]); }
        : function (chunk) {
            try { transformStreamDefaultControllerEnqueue(c, chunk); return resolvedWith(undefined); }
            catch (e) { return rejectedWith(e); }
        };
    var flushAlgorithm = dict.flush ? function () { return promiseCall(dict.flush, tr, [c]); } : function () { return resolvedWith(undefined); };
    var cancelAlgorithm = dict.cancel ? function (r) { return promiseCall(dict.cancel, tr, [r]); } : function () { return resolvedWith(undefined); };
    setUpTransformStreamDefaultController(stream, c, transformAlgorithm, flushAlgorithm, cancelAlgorithm);
}
function transformStreamDefaultControllerClearAlgorithms(c) {
    c[S.transformAlgorithm] = undefined; c[S.flushAlgorithm] = undefined; c[S.cancelAlgorithm] = undefined;
}
function transformStreamDefaultControllerEnqueue(c, chunk) {
    var stream = slot(c, 'stream'), readableController = slot(slot(stream, 'readable'), 'controller');
    if (!readableStreamDefaultControllerCanCloseOrEnqueue(readableController)) throw TE('Readable side is not in a state that permits enqueue');
    try { readableStreamDefaultControllerEnqueue(readableController, chunk); }
    catch (e) {
        transformStreamErrorWritableAndUnblockWrite(stream, e);
        throw slot(slot(stream, 'readable'), 'storedError');
    }
    var backpressure = readableStreamDefaultControllerHasBackpressure(readableController);
    if (backpressure !== slot(stream, 'backpressure')) transformStreamSetBackpressure(stream, true);
}
function transformStreamDefaultControllerError(c, e) { transformStreamError(slot(c, 'stream'), e); }
function transformStreamDefaultControllerPerformTransform(c, chunk) {
    var transformPromise = slot(c, 'transformAlgorithm')(chunk);
    return transformPromiseWith(transformPromise, undefined, function (r) {
        transformStreamError(slot(c, 'stream'), r);
        throw r;
    });
}
function transformStreamDefaultControllerTerminate(c) {
    var stream = slot(c, 'stream'), readableController = slot(slot(stream, 'readable'), 'controller');
    readableStreamDefaultControllerClose(readableController);
    var error = TE('TransformStream terminated');
    transformStreamErrorWritableAndUnblockWrite(stream, error);
}
function transformStreamDefaultSinkWriteAlgorithm(stream, chunk) {
    var c = slot(stream, 'controller');
    if (slot(stream, 'backpressure')) {
        var backpressureChangePromise = slot(stream, 'backpressureChangePromise').promise;
        return transformPromiseWith(backpressureChangePromise, function () {
            var writable = slot(stream, 'writable');
            var state = slot(writable, 'state');
            if (state === 'erroring') throw slot(writable, 'storedError');
            return transformStreamDefaultControllerPerformTransform(c, chunk);
        });
    }
    return transformStreamDefaultControllerPerformTransform(c, chunk);
}
function transformStreamDefaultSinkAbortAlgorithm(stream, reason) {
    var c = slot(stream, 'controller');
    if (slot(c, 'finishPromise') !== undefined) return slot(c, 'finishPromise').promise;
    var readable = slot(stream, 'readable');
    var fp = newPromise();
    c[S.finishPromise] = fp;
    var cancelPromise = slot(c, 'cancelAlgorithm')(reason);
    transformStreamDefaultControllerClearAlgorithms(c);
    uponPromise(cancelPromise, function () {
        if (slot(readable, 'state') === 'errored') fp.reject(slot(readable, 'storedError'));
        else { readableStreamDefaultControllerError(slot(readable, 'controller'), reason); fp.resolve(undefined); }
    }, function (r) {
        readableStreamDefaultControllerError(slot(readable, 'controller'), r);
        fp.reject(r);
    });
    return fp.promise;
}
function transformStreamDefaultSinkCloseAlgorithm(stream) {
    var c = slot(stream, 'controller');
    if (slot(c, 'finishPromise') !== undefined) return slot(c, 'finishPromise').promise;
    var readable = slot(stream, 'readable');
    var fp = newPromise();
    c[S.finishPromise] = fp;
    var flushPromise = slot(c, 'flushAlgorithm')();
    transformStreamDefaultControllerClearAlgorithms(c);
    uponPromise(flushPromise, function () {
        if (slot(readable, 'state') === 'errored') fp.reject(slot(readable, 'storedError'));
        else { readableStreamDefaultControllerClose(slot(readable, 'controller')); fp.resolve(undefined); }
    }, function (r) {
        readableStreamDefaultControllerError(slot(readable, 'controller'), r);
        fp.reject(r);
    });
    return fp.promise;
}
function transformStreamDefaultSourceCancelAlgorithm(stream, reason) {
    var c = slot(stream, 'controller');
    if (slot(c, 'finishPromise') !== undefined) return slot(c, 'finishPromise').promise;
    var writable = slot(stream, 'writable');
    var fp = newPromise();
    c[S.finishPromise] = fp;
    var cancelPromise = slot(c, 'cancelAlgorithm')(reason);
    transformStreamDefaultControllerClearAlgorithms(c);
    uponPromise(cancelPromise, function () {
        if (slot(writable, 'state') === 'errored') fp.reject(slot(writable, 'storedError'));
        else {
            writableStreamDefaultControllerErrorIfNeeded(slot(writable, 'controller'), reason);
            transformStreamUnblockWrite(stream);
            fp.resolve(undefined);
        }
    }, function (r) {
        writableStreamDefaultControllerErrorIfNeeded(slot(writable, 'controller'), r);
        transformStreamUnblockWrite(stream);
        fp.reject(r);
    });
    return fp.promise;
}
function transformStreamDefaultSourcePullAlgorithm(stream) {
    transformStreamSetBackpressure(stream, false);
    return slot(stream, 'backpressureChangePromise').promise;
}

/* =================================================================== queuing strategies */
var sizeFns = {};
function ByteLengthQueuingStrategy(init) {
    if (!new.target) throw TE("Constructor ByteLengthQueuingStrategy requires 'new'");
    if (!isObject(init)) throw TE('init must be an object');
    if (init.highWaterMark === undefined) throw TE("init.highWaterMark is required");
    mk(this, 'hwm', Number(init.highWaterMark));
}
function CountQueuingStrategy(init) {
    if (!new.target) throw TE("Constructor CountQueuingStrategy requires 'new'");
    if (!isObject(init)) throw TE('init must be an object');
    if (init.highWaterMark === undefined) throw TE("init.highWaterMark is required");
    mk(this, 'hwm', Number(init.highWaterMark));
}
sizeFns.byteLength = nameFn(function (chunk) { return chunk.byteLength; }, 'size', 1);
sizeFns.count = nameFn(function () { return 1; }, 'size', 0);
defineGetters(ByteLengthQueuingStrategy.prototype, {
    highWaterMark: function () { if (!(isObject(this) && Object.prototype.hasOwnProperty.call(this, S.hwm)) || this instanceof CountQueuingStrategy) throw TE('Illegal invocation'); return slot(this, 'hwm'); },
    size: function () { if (!(isObject(this) && Object.prototype.hasOwnProperty.call(this, S.hwm)) || this instanceof CountQueuingStrategy) throw TE('Illegal invocation'); return sizeFns.byteLength; }
});
defineGetters(CountQueuingStrategy.prototype, {
    highWaterMark: function () { if (!(isObject(this) && Object.prototype.hasOwnProperty.call(this, S.hwm)) || this instanceof ByteLengthQueuingStrategy) throw TE('Illegal invocation'); return slot(this, 'hwm'); },
    size: function () { if (!(isObject(this) && Object.prototype.hasOwnProperty.call(this, S.hwm)) || this instanceof ByteLengthQueuingStrategy) throw TE('Illegal invocation'); return sizeFns.count; }
});
setTag(ByteLengthQueuingStrategy, 'ByteLengthQueuingStrategy');
setTag(CountQueuingStrategy, 'CountQueuingStrategy');

/* ---- install ---- */
function iface(name, C, len) {
    Object.defineProperty(C, 'name', { value: name, configurable: true });
    Object.defineProperty(C, 'length', { value: len, configurable: true });
    Object.defineProperty(C, 'prototype', { writable: false, enumerable: false, configurable: false });
    Object.defineProperty(C.prototype, 'constructor', { value: C, writable: true, enumerable: false, configurable: true });
    Object.defineProperty(global, name, { value: C, writable: true, enumerable: false, configurable: true });
}
iface('ReadableStream', ReadableStream, 0);
iface('ReadableStreamDefaultReader', ReadableStreamDefaultReader, 1);
iface('ReadableStreamBYOBReader', ReadableStreamBYOBReader, 1);
iface('ReadableStreamDefaultController', ReadableStreamDefaultController, 0);
iface('ReadableByteStreamController', ReadableByteStreamController, 0);
iface('ReadableStreamBYOBRequest', ReadableStreamBYOBRequest, 0);
iface('WritableStream', WritableStream, 0);
iface('WritableStreamDefaultWriter', WritableStreamDefaultWriter, 1);
iface('WritableStreamDefaultController', WritableStreamDefaultController, 0);
iface('TransformStream', TransformStream, 0);
iface('TransformStreamDefaultController', TransformStreamDefaultController, 0);
iface('ByteLengthQueuingStrategy', ByteLengthQueuingStrategy, 1);
iface('CountQueuingStrategy', CountQueuingStrategy, 1);
/* ---- Transferable streams (Streams 8: cross-realm transform streams over a MessagePort) ---- */
function xsPost(port, type, value) { port.postMessage({ type: type, value: value }); }
function xsPostHandlingError(port, type, value) {
    try { xsPost(port, type, value); return null; }
    catch (e) { try { xsPost(port, 'error', e); } catch (e2) { } return e; }
}
function xsDisentangle(port) { try { port.close(); } catch (e) { } }
function xsCloneError() { return DOMEx('Failed to deserialize the message', 'DataCloneError'); }
function setUpCrossRealmTransformReadable(port) {
    var controller;
    port.addEventListener('message', function (ev) {
        var d = ev.data;
        if (!isObject(d)) return;
        try {
            if (d.type === 'chunk') readableStreamDefaultControllerEnqueue(controller, d.value);
            else if (d.type === 'close') { readableStreamDefaultControllerClose(controller); xsDisentangle(port); }
            else if (d.type === 'error') { readableStreamDefaultControllerError(controller, d.value); xsDisentangle(port); }
        } catch (e) { }
    });
    port.addEventListener('messageerror', function () {
        var err = xsCloneError();
        xsPostHandlingError(port, 'error', err);
        try { readableStreamDefaultControllerError(controller, err); } catch (e) { }
        xsDisentangle(port);
    });
    port.start();
    var stream = createReadableStream(function () { }, function () {
        xsPostHandlingError(port, 'pull', undefined);
        return resolvedWith(undefined);
    }, function (reason) {
        var r = xsPostHandlingError(port, 'error', reason);
        xsDisentangle(port);
        return r ? rejectedWith(r) : resolvedWith(undefined);
    }, 0);
    controller = slot(stream, 'controller');
    return stream;
}
function setUpCrossRealmTransformWritable(port) {
    var controller, backpressure = newPromise();
    var release = function () { if (backpressure) { backpressure.resolve(undefined); backpressure = undefined; } };
    port.addEventListener('message', function (ev) {
        var d = ev.data;
        if (!isObject(d)) return;
        if (d.type === 'pull') release();
        else if (d.type === 'error') { try { writableStreamDefaultControllerErrorIfNeeded(controller, d.value); } catch (e) { } release(); }
    });
    port.addEventListener('messageerror', function () {
        var err = xsCloneError();
        xsPostHandlingError(port, 'error', err);
        try { writableStreamDefaultControllerErrorIfNeeded(controller, err); } catch (e) { }
        xsDisentangle(port);
    });
    port.start();
    var stream = createWritableStream(function () { }, function (chunk) {
        if (!backpressure) { backpressure = newPromise(); backpressure.resolve(undefined); }
        return transformPromiseWith(backpressure.promise, function () {
            backpressure = newPromise();
            var r = xsPostHandlingError(port, 'chunk', chunk);
            if (r) { xsDisentangle(port); throw r; }
        });
    }, function () {
        xsPostHandlingError(port, 'close', undefined);
        xsDisentangle(port);
        return resolvedWith(undefined);
    }, function (reason) {
        var r = xsPostHandlingError(port, 'error', reason);
        xsDisentangle(port);
        return r ? rejectedWith(r) : resolvedWith(undefined);
    }, 1);
    controller = slot(stream, 'controller');
    return stream;
}
/* (the transfer steps: a record with the port the other end gets; and the transfer-receiving steps) */
function streamTransferOut(v) {
    if (isReadableStream(v)) {
        if (isReadableStreamLocked(v)) throw DOMEx('A ReadableStream could not be cloned because it was locked', 'DataCloneError');
        var mc = new global.MessageChannel(), w = setUpCrossRealmTransformWritable(mc.port1);
        setHandled(readableStreamPipeTo(v, w, false, false, false));
        return { xs: 'rs', port: mc.port2 };
    }
    if (isWritableStream(v)) {
        if (isWritableStreamLocked(v)) throw DOMEx('A WritableStream could not be cloned because it was locked', 'DataCloneError');
        var mc2 = new global.MessageChannel(), r = setUpCrossRealmTransformReadable(mc2.port1);
        setHandled(readableStreamPipeTo(r, v, false, false, false));
        return { xs: 'ws', port: mc2.port2 };
    }
    if (isTransformStream(v)) {
        var rd = slot(v, 'readable'), wr = slot(v, 'writable');
        if (isReadableStreamLocked(rd) || isWritableStreamLocked(wr)) throw DOMEx('A TransformStream could not be cloned because it was locked', 'DataCloneError');
        return { xs: 'ts', r: streamTransferOut(rd), w: streamTransferOut(wr) };
    }
    return null;
}
function streamTransferIn(rec) {
    if (rec.xs === 'rs') return setUpCrossRealmTransformReadable(rec.port);
    if (rec.xs === 'ws') return setUpCrossRealmTransformWritable(rec.port);
    var t = Object.create(TransformStream.prototype);
    mk(t, 'readable', streamTransferIn(rec.r));
    mk(t, 'writable', streamTransferIn(rec.w));
    mk(t, 'backpressure', undefined);
    mk(t, 'backpressureChangePromise', undefined);
    mk(t, 'controller', undefined);
    return t;
}
/* ================================================================ Encoding's streams: TextDecoderStream and
 * TextEncoderStream, a TextDecoder / UTF-8 encoder over a TransformStream (Encoding 7) */
(function () {
    if (typeof global.TextDecoder !== 'function' || Object.prototype.hasOwnProperty.call(global, 'TextDecoderStream')) return;
    var TDS = new WeakMap(), TES = new WeakMap();
    var bad = function (what) { return new TypeError('Illegal invocation'); };
    function TextDecoderStream(label, options) {
        if (!new.target) throw new TypeError("Failed to construct 'TextDecoderStream': Please use the 'new' operator.");
        var dec = new global.TextDecoder(label === undefined ? 'utf-8' : label, options);
        var ts = new TransformStream({
            transform: function (chunk, c) {
                var isBuf = chunk instanceof ArrayBuffer || ArrayBuffer.isView(chunk) || (typeof SharedArrayBuffer === 'function' && chunk instanceof SharedArrayBuffer);
                if (!isBuf) throw new TypeError("Failed to execute 'transform' on 'TextDecoderStream': The provided value is not of type '(ArrayBuffer or ArrayBufferView)'.");
                /* (a detached buffer: no bytes, decode's to say, as a view over it can't be made) */
                var det = (chunk instanceof ArrayBuffer && chunk.detached) || (ArrayBuffer.isView(chunk) && chunk.buffer && chunk.buffer.detached);
                var u = det ? chunk : chunk instanceof ArrayBuffer || (typeof SharedArrayBuffer === 'function' && chunk instanceof SharedArrayBuffer) ? new Uint8Array(chunk) : new Uint8Array(chunk.buffer, chunk.byteOffset, chunk.byteLength);
                if (!det && typeof SharedArrayBuffer === 'function' && u.buffer instanceof SharedArrayBuffer) u = u.slice();
                var out = dec.decode(u, { stream: true });
                if (out) c.enqueue(out);
            },
            flush: function (c) { var out = dec.decode(); if (out) c.enqueue(out); }
        });
        TDS.set(this, { dec: dec, ts: ts });
    }
    function TextEncoderStream() {
        if (!new.target) throw new TypeError("Failed to construct 'TextEncoderStream': Please use the 'new' operator.");
        var enc = new global.TextEncoder(), pending = null;
        var ts = new TransformStream({
            transform: function (chunk, c) {
                var str = String(chunk);
                if (pending !== null) { str = pending + str; pending = null; }
                if (!str) return;
                var last = str.charCodeAt(str.length - 1);
                if (last >= 0xd800 && last <= 0xdbff) { pending = str.slice(-1); str = str.slice(0, -1); }
                if (str) c.enqueue(enc.encode(str));
            },
            flush: function (c) { if (pending !== null) { c.enqueue(new Uint8Array([0xef, 0xbf, 0xbd])); pending = null; } }
        });
        TES.set(this, { ts: ts });
    }
    var acc = function (P, map, name, names) {
        Object.keys(names).forEach(function (n) {
            var g = { ['get ' + n]: function () { var st = map.get(this); if (!st) throw bad(); return names[n](st); } }['get ' + n];
            Object.defineProperty(P, n, { get: g, enumerable: true, configurable: true });
        });
        Object.defineProperty(P, Symbol.toStringTag, { value: name, configurable: true });
    };
    acc(TextDecoderStream.prototype, TDS, 'TextDecoderStream', {
        encoding: function (st) { return st.dec.encoding; }, fatal: function (st) { return st.dec.fatal; },
        ignoreBOM: function (st) { return st.dec.ignoreBOM; }, readable: function (st) { return st.ts.readable; }, writable: function (st) { return st.ts.writable; }
    });
    acc(TextEncoderStream.prototype, TES, 'TextEncoderStream', {
        encoding: function () { return 'utf-8'; }, readable: function (st) { return st.ts.readable; }, writable: function (st) { return st.ts.writable; }
    });
    Object.defineProperty(TextDecoderStream, 'length', { value: 0 });
    Object.defineProperty(global, 'TextDecoderStream', { value: TextDecoderStream, writable: true, configurable: true });
    Object.defineProperty(global, 'TextEncoderStream', { value: TextEncoderStream, writable: true, configurable: true });
})();
/* (for the engine's own users: fetch bodies, compression, encoding streams) */
Object.defineProperty(global, '__cyberStreams', { value: {
    transferOut: streamTransferOut, transferIn: streamTransferIn,
    createReadableStream: createReadableStream, createReadableByteStream: createReadableByteStream,
    readableStreamDefaultControllerEnqueue: readableStreamDefaultControllerEnqueue, readableStreamDefaultControllerClose: readableStreamDefaultControllerClose,
    readableStreamDefaultControllerError: readableStreamDefaultControllerError, readableByteStreamControllerEnqueue: readableByteStreamControllerEnqueue,
    readableByteStreamControllerClose: readableByteStreamControllerClose, readableByteStreamControllerError: readableByteStreamControllerError,
    isReadableStreamLocked: isReadableStreamLocked, isDisturbed: function (s) { return slot(s, 'disturbed'); },
    acquireReader: acquireReadableStreamDefaultReader, readerRead: readableStreamDefaultReaderRead, readableStreamCancel: readableStreamCancel,
    tee: readableStreamTee, state: function (s) { return slot(s, 'state'); }, controller: function (s) { return slot(s, 'controller'); },
    releaseReader: readableStreamDefaultReaderRelease, storedError: function (s) { return slot(s, 'storedError'); },
    isReadableStream: function (s) { return isObject(s) && Object.prototype.hasOwnProperty.call(s, S.state) && s instanceof ReadableStream; }
}, configurable: true });
})
