/*
 * weblocks.js - the Web Locks API (W3C, https://w3c.github.io/web-locks/): navigator.locks, LockManager's
 * request() and query(), Lock.  The lock manager is the origin's, shared by the realms of this heap (windows,
 * frames, workers: __cyberShared, platform_api.c).  Installed by platform_api_install (fn(global, window)).
 */
(function (global, win) {
'use strict';
if (typeof global.LockManager === 'function' || global.isSecureContext === false) return;
/* (a worker's: secure as its creator is, worker_api.c sets __cyberWorkerSecure) */
if (global.__cyberRealmKind && global.__cyberWorkerInsecure) return;

function TE(m) { return new TypeError(m); }
function DE(name, m) { return new global.DOMException(m, name); }
function isObj(x) { return x !== null && (typeof x === 'object' || typeof x === 'function'); }
function iface(name, C) {
    Object.defineProperty(C, 'name', { value: name, configurable: true });
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
    Object.defineProperty(C, 'prototype', { writable: false, enumerable: false, configurable: false });
    Object.defineProperty(global, name, { value: C, writable: true, configurable: true });
}
function illegal(name) { return function () { throw TE("Failed to construct '" + name + "': Illegal constructor"); }; }
function methods(proto, list, lens) {
    Object.keys(list).forEach(function (k) {
        var f = list[k];
        Object.defineProperty(f, 'name', { value: k });
        if (lens && lens[k] !== undefined) Object.defineProperty(f, 'length', { value: lens[k] });
        Object.defineProperty(proto, k, { value: f, writable: true, enumerable: true, configurable: true });
    });
}
function getters(proto, list) {
    Object.keys(list).forEach(function (k) {
        var f = list[k];
        Object.defineProperty(f, 'name', { value: 'get ' + k });
        Object.defineProperty(proto, k, { get: f, enumerable: true, configurable: true });
    });
}
function task(f) { global.setTimeout(f, 0); }

/* ================================================================ the origin's lock manager */
var mgr_ = null;
function originOf() { try { return String(global.origin !== undefined ? global.origin : global.location.origin); } catch (e) { return 'null'; } }
function mgr() {
    if (mgr_) return mgr_;
    var shared = global.__cyberShared || {};
    var all = shared.locks || (shared.locks = Object.create(null));
    var o = originOf();
    mgr_ = all[o] || (all[o] = { held: [], queues: new Map() });
    return mgr_;
}
/* (made when first asked for: no randomness taken at install, the page's Math.random sequence as it was) */
var clientId_ = null;
function clientIdNow() {
    if (clientId_) return clientId_;
    var h = '0123456789abcdef', s = '';
    for (var i = 0; i < 32; i++) { s += h[Math.floor(Math.random() * 16)]; if (i === 7 || i === 11 || i === 15 || i === 19) s += '-'; }
    return (clientId_ = s);
}

/* ---- Lock ---- */
var LS = new WeakMap();
var Lock = illegal('Lock');
iface('Lock', Lock);
getters(Lock.prototype, {
    name: function () { var s = LS.get(this); if (!s) throw TE('Illegal invocation'); return s.name; },
    mode: function () { var s = LS.get(this); if (!s) throw TE('Illegal invocation'); return s.mode; }
});

/* (a request is grantable: an exclusive one with nothing held and none ahead of it, a shared one with no
 * exclusive held and none ahead but shared ones; Web Locks 4.3) */
function grantable(m, r) {
    var held = m.held.filter(function (l) { return l.name === r.name; });
    var q = m.queues.get(r.name) || [];
    var ahead = q.slice(0, q.indexOf(r) < 0 ? q.length : q.indexOf(r));
    if (r.mode === 'exclusive') return held.length === 0 && ahead.length === 0;
    return !held.some(function (l) { return l.mode === 'exclusive'; }) && ahead.every(function (x) { return x.mode === 'shared'; }) && ahead.length === 0 ||
           (!held.some(function (l) { return l.mode === 'exclusive'; }) && ahead.length === 0);
}
function processQueue(m, name) {
    var q = m.queues.get(name);
    if (!q) return;
    while (q.length) {
        var r = q[0];
        var held = m.held.filter(function (l) { return l.name === name; });
        if (r.mode === 'exclusive' ? held.length : held.some(function (l) { return l.mode === 'exclusive'; })) break;
        q.shift();
        grant(m, r);
        if (r.mode === 'exclusive') break;
    }
    if (!q.length) m.queues.delete(name);
}
function grant(m, r) {
    var l = { name: r.name, mode: r.mode, clientId: r.clientId, request: r, released: false };
    m.held.push(l);
    if (r.abortOff) r.abortOff();
    task(function () { run(m, r, l); });
}
function release(m, l) {
    if (l.released) return;
    l.released = true;
    var i = m.held.indexOf(l);
    if (i >= 0) m.held.splice(i, 1);
    processQueue(m, l.name);
}
function run(m, r, l) {
    if (l.released) return;      /* (stolen before its callback ran) */
    var lock = Object.create(Lock.prototype);
    LS.set(lock, { name: r.name, mode: r.mode });
    var p;
    try { p = Promise.resolve(r.callback.call(undefined, lock)); } catch (e) { p = Promise.reject(e); }
    r.waiting(p);
    p.then(function () { release(m, l); }, function () { release(m, l); });
}

/* ---- LockManager ---- */
var LockManager = illegal('LockManager');
iface('LockManager', LockManager);
var manager = Object.create(LockManager.prototype);
methods(LockManager.prototype, {
    request: function (name, a, b) {
        if (this !== manager) return Promise.reject(TE('Illegal invocation'));
        var options = {}, callback;
        if (arguments.length < 2) return Promise.reject(TE("Failed to execute 'request' on 'LockManager': 2 arguments required, but only " + arguments.length + ' present.'));
        if (arguments.length >= 3) { options = a === undefined || a === null ? {} : a; callback = b; }
        else callback = a;
        if (typeof callback !== 'function') return Promise.reject(TE("Failed to execute 'request' on 'LockManager': The callback provided as parameter " + (arguments.length >= 3 ? 3 : 2) + ' is not a function.'));
        if (!isObj(options)) return Promise.reject(TE("Failed to execute 'request' on 'LockManager': The provided value is not of type 'LockOptions'."));
        name = String(name);
        var mode = options.mode === undefined ? 'exclusive' : String(options.mode);
        if (mode !== 'exclusive' && mode !== 'shared') return Promise.reject(TE("Failed to execute 'request' on 'LockManager': The provided value '" + mode + "' is not a valid enum value of type LockMode."));
        var ifAvailable = !!options.ifAvailable, steal = !!options.steal, signal = options.signal;
        if (signal !== undefined && !(global.AbortSignal && signal instanceof global.AbortSignal)) return Promise.reject(TE("Failed to execute 'request' on 'LockManager': member signal is not of type AbortSignal."));
        if (originOf() === 'null') return Promise.reject(DE('SecurityError', 'Access to the Locks API is denied in this context.'));
        if (name.charAt(0) === '-') return Promise.reject(DE('NotSupportedError', "Names cannot start with '-'."));
        if (steal && ifAvailable) return Promise.reject(DE('NotSupportedError', "The 'steal' and 'ifAvailable' options cannot be used together."));
        if (steal && mode !== 'exclusive') return Promise.reject(DE('NotSupportedError', "The 'steal' option may only be used with 'exclusive' locks."));
        if (signal && (steal || ifAvailable)) return Promise.reject(DE('NotSupportedError', "The 'signal' option may not be used with the 'steal' or 'ifAvailable' options."));
        if (signal && signal.aborted) return Promise.reject(signal.reason);
        var m = mgr();
        return new Promise(function (resolve, reject) {
            var r = { name: name, mode: mode, callback: callback, clientId: clientIdNow(), abortOff: null, settled: false };
            r.waiting = function (p) { p.then(function (v) { if (!r.settled) { r.settled = true; resolve(v); } }, function (e) { if (!r.settled) { r.settled = true; reject(e); } }); };
            r.fail = function (e) { if (!r.settled) { r.settled = true; reject(e); } };
            if (steal) {
                m.held.filter(function (l) { return l.name === name; }).forEach(function (l) {
                    l.released = true;
                    m.held.splice(m.held.indexOf(l), 1);
                    l.request.fail(DE('AbortError', 'The lock was stolen.'));
                });
                grant(m, r);
                return;
            }
            var q = m.queues.get(name);
            var held = m.held.filter(function (l) { return l.name === name; });
            var can = (!q || !q.length) && (mode === 'exclusive' ? !held.length : !held.some(function (l) { return l.mode === 'exclusive'; }));
            if (ifAvailable && !can) {
                /* (not available: the callback with null) */
                task(function () {
                    var p;
                    try { p = Promise.resolve(callback.call(undefined, null)); } catch (e) { p = Promise.reject(e); }
                    r.waiting(p);
                });
                return;
            }
            if (can && !signal) { grant(m, r); return; }
            if (!q) { q = []; m.queues.set(name, q); }
            q.push(r);
            if (signal) {
                var onAbort = function () {
                    var qq = m.queues.get(name), i = qq ? qq.indexOf(r) : -1;
                    if (i < 0) return;
                    qq.splice(i, 1);
                    if (!qq.length) m.queues.delete(name);
                    r.fail(signal.reason);
                    processQueue(m, name);
                };
                signal.addEventListener('abort', onAbort);
                r.abortOff = function () { signal.removeEventListener('abort', onAbort); };
                task(function () { processQueue(m, name); });
            }
        });
    },
    query: function () {
        if (this !== manager) return Promise.reject(TE('Illegal invocation'));
        if (originOf() === 'null') return Promise.reject(DE('SecurityError', 'Access to the Locks API is denied in this context.'));
        var m = mgr();
        var held = m.held.map(function (l) { return { name: l.name, mode: l.mode, clientId: l.clientId }; });
        var pending = [];
        m.queues.forEach(function (q) { q.forEach(function (r) { pending.push({ name: r.name, mode: r.mode, clientId: r.clientId }); }); });
        return Promise.resolve({ held: held, pending: pending });
    }
}, { request: 2, query: 0 });
void grantable;

(function () {
    var N = global.WorkerNavigator && global.navigator instanceof global.WorkerNavigator ? global.WorkerNavigator : global.Navigator;
    var proto = N && N.prototype;
    if (!proto && global.navigator) proto = Object.getPrototypeOf(global.navigator);
    if (!proto) return;
    var get = function () { return manager; };
    Object.defineProperty(get, 'name', { value: 'get locks' });
    try { Object.defineProperty(proto, 'locks', { get: get, enumerable: true, configurable: true }); } catch (e) { }
    if (global.__cyberSecureOnly) global.__cyberSecureOnly.push('LockManager', 'Lock', [proto, 'locks']);
})();
})(typeof globalThis !== 'undefined' ? globalThis : this, typeof window !== 'undefined' ? window : undefined);
