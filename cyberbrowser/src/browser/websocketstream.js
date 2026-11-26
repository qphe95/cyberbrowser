/*
 * websocketstream.js - WebSocketStream and WebSocketError (WHATWG WebSockets,
 * https://websockets.spec.whatwg.org/#the-websocketstream-interface) over the
 * engine's WebSocket: opened/closed promises, a ReadableStream of messages
 * and a WritableStream of what to send.  Installed in each realm by
 * platform_api_install (browser/platform_api.c), as fn(global, window).
 */
(function (global, win) {
'use strict';
var WS = global.WebSocket, DE = global.DOMException;
if (typeof WS !== 'function' || typeof DE !== 'function' || typeof global.ReadableStream !== 'function') return;
function TE(m) { return new TypeError(m); }
function utf8Len(s) { return new global.TextEncoder().encode(s).length; }
/* (a close code and reason as given: the code checked, a reason alone meaning 1000) */
function closeArgs(code, reason, what) {
    if (code !== undefined && code !== null) {
        code = Number(code);
        if (!isFinite(code)) throw TE("Failed to execute '" + what + "': Value is not of type 'unsigned short'.");
        code = (Math.trunc(code) % 65536 + 65536) % 65536;
        if (code !== 1000 && (code < 3000 || code > 4999)) throw new DE("Failed to execute '" + what + "': The close code must be either 1000, or between 3000 and 4999. " + code + ' is neither.', 'InvalidAccessError');
    } else code = null;
    reason = reason === undefined ? '' : String(reason).toWellFormed();
    if (utf8Len(reason) > 123) throw new DE("Failed to execute '" + what + "': The close reason must not be greater than 123 UTF-8 bytes.", 'SyntaxError');
    if (code === null && reason !== '') code = 1000;
    return { code: code, reason: reason };
}

/* ---- WebSocketError ---- */
var WSE = new WeakMap();
function WebSocketError(message, init) {
    if (!new.target) throw TE("Failed to construct 'WebSocketError': Please use the 'new' operator");
    message = message === undefined ? '' : String(message);
    if (init !== undefined && init !== null && typeof init !== 'object') throw TE("Failed to construct 'WebSocketError': The provided value is not of type 'WebSocketCloseInfo'.");
    var a = closeArgs(init ? init.closeCode : undefined, init ? init.reason : undefined, 'WebSocketError');
    var e = Reflect.construct(DE, [message, 'WebSocketError'], new.target);
    /* (the DOMException constructor here makes its own prototype's: a subclass's put right) */
    if (Object.getPrototypeOf(e) !== new.target.prototype) Object.setPrototypeOf(e, new.target.prototype);
    WSE.set(e, { closeCode: a.code, reason: a.reason });
    return e;
}
WebSocketError.prototype = Object.create(DE.prototype, { constructor: { value: WebSocketError, writable: true, configurable: true } });
Object.setPrototypeOf(WebSocketError, DE);
['closeCode', 'reason'].forEach(function (k) {
    Object.defineProperty(WebSocketError.prototype, k, { enumerable: true, configurable: true,
        get: Object.defineProperty(function () { var s = WSE.get(this); if (!s) throw TE('Illegal invocation'); return s[k]; }, 'name', { value: 'get ' + k }) });
});
function wsError(message, code, reason) {
    var e = Reflect.construct(DE, [message, 'WebSocketError'], WebSocketError);
    if (Object.getPrototypeOf(e) !== WebSocketError.prototype) Object.setPrototypeOf(e, WebSocketError.prototype);
    WSE.set(e, { closeCode: code === undefined ? null : code, reason: reason || '' });
    return e;
}

/* ---- WebSocketStream ---- */
var ST = new WeakMap();
function st(o) { var s = ST.get(o); if (!s) throw TE('Illegal invocation'); return s; }
function deferred() { var d = {}; d.promise = new Promise(function (res, rej) { d.resolve = res; d.reject = rej; }); d.promise.catch(function () { }); return d; }
function isShared(b) { return typeof SharedArrayBuffer !== 'undefined' && b instanceof SharedArrayBuffer || Object.prototype.toString.call(b) === '[object SharedArrayBuffer]'; }
function WebSocketStream(url, options) {
    if (!new.target) throw TE("Failed to construct 'WebSocketStream': Please use the 'new' operator");
    if (arguments.length < 1) throw TE("Failed to construct 'WebSocketStream': 1 argument required, but only 0 present.");
    url = String(url);
    var protocols = [], signal = null;
    if (options !== undefined && options !== null) {
        if (typeof options !== 'object') throw TE("Failed to construct 'WebSocketStream': The provided value is not of type 'WebSocketStreamOptions'.");
        if (options.protocols !== undefined) {
            if (options.protocols === null || typeof options.protocols !== 'object' || typeof options.protocols[Symbol.iterator] !== 'function') throw TE("Failed to construct 'WebSocketStream': protocols is not a sequence.");
            protocols = Array.from(options.protocols, String);
        }
        if (options.signal !== undefined) {
            if (options.signal !== null && !(global.AbortSignal && options.signal instanceof global.AbortSignal)) throw TE("Failed to construct 'WebSocketStream': signal is not an AbortSignal.");
            signal = options.signal;
        }
    }
    var s = { ws: null, pending: 0, ise: null, opened: deferred(), closed: deferred(), wasOpen: false, closing: false, rc: null, wc: null, readable: null, writable: null, done: false };
    ST.set(this, s);
    if (signal && signal.aborted) {
        /* (the URL still checked: a bad one throws) */
        try { new global.URL(url, global.location && global.location.href); } catch (e) { throw new DE("Failed to construct 'WebSocketStream': The URL '" + url + "' is invalid.", 'SyntaxError'); }
        s.opened.reject(signal.reason);
        s.closed.reject(signal.reason);
        s.done = true;
        return;
    }
    var ws = new WS(url, protocols);
    ws.binaryType = 'arraybuffer';
    s.ws = ws;
    var self = this;
    if (signal) signal.addEventListener('abort', function () {
        if (s.wasOpen || s.done) return;
        s.done = true;
        s.opened.reject(signal.reason);
        s.closed.reject(signal.reason);
        try { ws.close(); } catch (e) { }
    });
    s.readable = new global.ReadableStream({
        start: function (c) { s.rc = c; },
        cancel: function (reason) { closeFrom(s, reason); }
    });
    s.writable = new global.WritableStream({
        start: function (c) { s.wc = c; },
        write: function (chunk) {
            if (ws.readyState !== WS.OPEN) throw TE('The WebSocket is not open.');
            var data;
            if (chunk instanceof ArrayBuffer || Object.prototype.toString.call(chunk) === '[object ArrayBuffer]') {
                if (chunk.resizable) throw TE('A resizable ArrayBuffer cannot be sent.');
                data = chunk.slice(0);
            } else if (ArrayBuffer.isView(chunk)) {
                if (isShared(chunk.buffer)) throw TE('A view on a SharedArrayBuffer cannot be sent.');
                if (chunk.buffer.resizable) throw TE('A view on a resizable ArrayBuffer cannot be sent.');
                data = new Uint8Array(chunk.buffer, chunk.byteOffset, chunk.byteLength).slice();
            } else if (isShared(chunk)) throw TE('A SharedArrayBuffer cannot be sent.');
            else {
                if (typeof chunk === 'symbol') throw TE('A Symbol cannot be sent.');
                data = String(chunk);
            }
            ws.send(data);
            /* (sent once what is buffered has gone; the socket closing first, an InvalidStateError, the stream's error too) */
            s.pending++;
            return new Promise(function (res, rej) {
                var check = function () {
                    if (s.ise && (ws.bufferedAmount > 0 || ws.readyState === WS.CLOSED)) { s.pending--; rej(s.ise); }
                    else if (ws.bufferedAmount === 0) { s.pending--; res(); }
                    else global.setTimeout(check, 1);
                };
                check();
            });
        },
        close: function () { closeFrom(s, undefined); return s.closed.promise.then(function () { }, function () { }); },
        abort: function (reason) { closeFrom(s, reason); }
    });
    ws.addEventListener('open', function () {
        if (s.done) return;
        s.wasOpen = true;
        s.opened.resolve({ readable: s.readable, writable: s.writable, extensions: ws.extensions, protocol: ws.protocol });
    });
    ws.addEventListener('message', function (e) {
        var d = e.data;
        try { s.rc.enqueue(typeof d === 'string' ? d : new Uint8Array(d)); } catch (x) { }
    });
    ws.addEventListener('close', function (e) {
        if (s.done && !s.wasOpen) return;
        var first = !s.done;
        s.done = true;
        var err = wsError('The WebSocket was closed.', e.code, e.reason);
        /* (data not all sent: not a clean close, whatever the close frames said) */
        var unsent = s.pending > 0 || ws.bufferedAmount > 0;
        s.ise = new DE('The WebSocket was closed.', 'InvalidStateError');
        if (!s.wasOpen) {
            var fe = wsError('The WebSocket connection could not be established.', 1006, '');
            s.opened.reject(fe);
            s.closed.reject(fe);
        } else if (e.wasClean && !unsent) {
            s.closed.resolve({ closeCode: e.code, reason: e.reason });
            try { s.rc.close(); } catch (x) { }
            try { s.wc.error(s.ise); } catch (x) { }
        } else {
            s.closed.reject(err);
            try { s.rc.error(err); } catch (x) { }
            /* (a write in flight rejects with the InvalidStateError, which errors the stream with it; else the
             * stream errors with the close's error) */
            if (!s.pending) { try { s.wc.error(err); } catch (x) { } }
        }
        void first;
    });
}
/* (close from the page: a WebSocketError's code and reason, else none) */
function closeFrom(s, reason) {
    if (!s.ws || s.closing) return;
    s.closing = true;
    var code, why = '';
    if (reason !== null && typeof reason === 'object' && WSE.has(reason)) { var w = WSE.get(reason); code = w.closeCode; why = w.reason; }
    try {
        if (code === null || code === undefined) { if (why) s.ws.close(1000, why); else s.ws.close(); }
        else s.ws.close(code, why);
    } catch (e) { try { s.ws.close(); } catch (x) { } }
}
Object.defineProperty(WebSocketStream.prototype, 'close', { writable: true, enumerable: true, configurable: true, value: Object.defineProperty(function close(closeInfo) {
    var s = st(this);
    if (closeInfo !== undefined && closeInfo !== null && typeof closeInfo !== 'object') throw TE("Failed to execute 'close' on 'WebSocketStream': The provided value is not of type 'WebSocketCloseInfo'.");
    var a = closeArgs(closeInfo ? closeInfo.closeCode : undefined, closeInfo ? closeInfo.reason : undefined, 'close');
    if (!s.ws || s.closing) return;
    s.closing = true;
    if (s.ws.readyState === WS.CONNECTING && !s.done) {
        s.done = true;
        var e = wsError('The WebSocket was closed before it opened.', null, '');
        s.opened.reject(e);
        s.closed.reject(e);
    }
    if (a.code === null) s.ws.close(); else s.ws.close(a.code, a.reason);
}, 'length', { value: 0 }) });
['url', 'opened', 'closed'].forEach(function (k) {
    Object.defineProperty(WebSocketStream.prototype, k, { enumerable: true, configurable: true,
        get: Object.defineProperty(function () {
            var s = st(this);
            if (k === 'url') return s.ws ? s.ws.url : '';
            return s[k].promise;
        }, 'name', { value: 'get ' + k }) });
});
[['WebSocketStream', WebSocketStream, 1], ['WebSocketError', WebSocketError, 0]].forEach(function (p) {
    Object.defineProperty(p[1], 'length', { value: p[2] });
    Object.defineProperty(p[1], 'prototype', { writable: false });
    Object.defineProperty(p[1].prototype, Symbol.toStringTag, { value: p[0], configurable: true });
    Object.defineProperty(global, p[0], { value: p[1], writable: true, enumerable: false, configurable: true });
});
})
