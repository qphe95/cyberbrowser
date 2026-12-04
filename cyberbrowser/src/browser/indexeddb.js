/*
 * indexeddb.js - Indexed Database API 3.0 (https://w3c.github.io/IndexedDB/):
 * IDBFactory, IDBOpenDBRequest/IDBRequest, IDBDatabase, IDBTransaction,
 * IDBObjectStore, IDBIndex, IDBCursor(WithValue), IDBKeyRange and
 * IDBVersionChangeEvent, over databases kept in memory per origin (shared
 * by the same-origin windows of a tab).  Keys, key paths, key generators,
 * transactions (scheduled by scope, aborted with an undo log), upgrades
 * with their versionchange/blocked events, and cursors as the spec has
 * them.  Installed in each realm by platform_api_install
 * (browser/platform_api.c), as fn(global, window).
 */
(function (global, win) {
'use strict';
if (typeof global.EventTarget !== 'function' || typeof global.Event !== 'function') return;
var ET = global.EventTarget, Ev = global.Event, microtasks = global.__cyberMicrotasks;
function TE(m) { return new TypeError(m); }
function DE(name, m) { return new global.DOMException(m || name, name); }
function isObj(x) { return x !== null && (typeof x === 'object' || typeof x === 'function'); }
/* (between DOMContentLoaded and load the database's tasks wait for the load event, at most HOLD_MS: a task
 * source the event loop may run later (HTML 8.1.7.3).  YouTube's sampled session replay starts from a
 * transaction's callback right then and serializes every rule of its 3.2 MB sheet, ~1 s, and when it came
 * first the load event waited for it.  The order of the held tasks is kept.) */
var HOLD_MS = 1500, held = null, holdDone = false;
function flushHeld() {
    var q = held;
    held = null;
    holdDone = true;
    if (q) for (var k = 0; k < q.length; k++) global.setTimeout(q[k], 0);
}
function holding() {
    if (held) return true;
    if (holdDone) return false;
    var d = global.document;
    if (!d || d.readyState !== 'interactive' || global.__cyberIdbNoHold || typeof global.addEventListener !== 'function') return false;
    held = [];
    global.addEventListener('load', flushHeld, { once: true });
    global.setTimeout(flushHeld, HOLD_MS);
    return true;
}
/* (a task queued before DOMContentLoaded that runs after it waits too) */
function later(f) { if (holding()) held.push(f); else global.setTimeout(function () { if (holding()) held.push(f); else f(); }, 0); }

/* ================================================================ keys */
/* (a key: { t: 1 number, 2 date, 3 string, 4 binary, 5 array, v }) */
var INVALID = {};
function isDate(x) { try { Date.prototype.getTime.call(x); return true; } catch (e) { return false; } }
function isBuffer(x) { return x instanceof ArrayBuffer || ArrayBuffer.isView(x) || Object.prototype.toString.call(x) === '[object ArrayBuffer]' || (typeof SharedArrayBuffer !== 'undefined' && x instanceof SharedArrayBuffer); }
function bufferBytes(x) {
    if (ArrayBuffer.isView(x)) { if (x.buffer.detached) return null; return new Uint8Array(x.buffer, x.byteOffset, x.byteLength).slice(); }
    if (x.detached) return null;
    return new Uint8Array(x).slice();
}
function toKey(input, seen) {
    if (typeof input === 'number') return input !== input ? INVALID : { t: 1, v: input };
    if (typeof input === 'string') return { t: 3, v: input };
    if (!isObj(input)) return INVALID;
    if (isDate(input)) { var ms = Date.prototype.getTime.call(input); return ms !== ms ? INVALID : { t: 2, v: ms }; }
    if (isBuffer(input)) { var b = bufferBytes(input); return b ? { t: 4, v: b } : INVALID; }
    if (Array.isArray(input)) {
        seen = seen || [];
        if (seen.indexOf(input) >= 0) return INVALID;
        seen.push(input);
        var keys = [], len = input.length;
        for (var i = 0; i < len; i++) {
            if (!Object.prototype.hasOwnProperty.call(input, i)) return INVALID;
            var k = toKey(input[i], seen);
            if (k === INVALID) return INVALID;
            keys.push(k);
        }
        seen.pop();
        return { t: 5, v: keys };
    }
    return INVALID;
}
function cmp(a, b) {
    if (a.t !== b.t) return a.t > b.t ? 1 : -1;
    switch (a.t) {
    case 1: case 2: return a.v === b.v ? 0 : a.v > b.v ? 1 : -1;
    case 3: return a.v === b.v ? 0 : a.v > b.v ? 1 : -1;
    case 4: {
        var n = Math.min(a.v.length, b.v.length);
        for (var i = 0; i < n; i++) if (a.v[i] !== b.v[i]) return a.v[i] > b.v[i] ? 1 : -1;
        return a.v.length === b.v.length ? 0 : a.v.length > b.v.length ? 1 : -1;
    }
    case 5: {
        var m = Math.min(a.v.length, b.v.length);
        for (var j = 0; j < m; j++) { var c = cmp(a.v[j], b.v[j]); if (c) return c; }
        return a.v.length === b.v.length ? 0 : a.v.length > b.v.length ? 1 : -1;
    }
    }
    return 0;
}
function keyValue(k) {
    switch (k.t) {
    case 1: return k.v;
    case 2: return new Date(k.v);
    case 3: return k.v;
    case 4: return k.v.slice().buffer;
    case 5: return k.v.map(keyValue);
    }
}

/* ---- key paths ---- */
var IDENT = /^[$_\p{ID_Start}][$‌‍\p{ID_Continue}]*$/u;
function validKeyPathString(s) {
    if (s === '') return true;
    return s.split('.').every(function (p) { return IDENT.test(p); });
}
function validKeyPath(kp) {
    if (typeof kp === 'string') return validKeyPathString(kp);
    if (Array.isArray(kp)) return kp.length > 0 && kp.every(function (p) { return typeof p === 'string' && validKeyPathString(p); });
    return false;
}
function convertKeyPath(v) {
    /* (DOMString or sequence<DOMString>) */
    if (isObj(v) && typeof v[Symbol.iterator] === 'function' && typeof v !== 'string') return Array.from(v, String);
    return String(v);
}
var FAIL = {};
function evalKeyPathRaw(value, kp) {
    if (Array.isArray(kp)) {
        var out = [];
        for (var i = 0; i < kp.length; i++) {
            var r = evalKeyPathRaw(value, kp[i]);
            if (r === FAIL) return FAIL;
            out.push(r);
        }
        return out;
    }
    if (kp === '') return value;
    var ids = kp.split('.');
    for (var j = 0; j < ids.length; j++) {
        var id = ids[j];
        if (typeof value === 'string' && id === 'length') { value = value.length; continue; }
        if (Array.isArray(value) && id === 'length') { value = value.length; continue; }
        if (isObj(value) && global.Blob && value instanceof global.Blob && (id === 'size' || id === 'type')) { value = value[id]; continue; }
        if (isObj(value) && global.File && value instanceof global.File && (id === 'name' || id === 'lastModified')) { value = value[id]; continue; }
        if (isObj(value) && global.File && value instanceof global.File && id === 'lastModifiedDate') { value = new Date(value.lastModified); continue; }
        if (!isObj(value)) return FAIL;
        if (!Object.prototype.hasOwnProperty.call(value, id)) return FAIL;
        value = value[id];
        if (value === undefined) return FAIL;
    }
    return value;
}
/* (the key a key path gives a value: FAIL when there is none, INVALID when it is no key) */
function evalKeyPath(value, kp) {
    var r = evalKeyPathRaw(value, kp);
    if (r === FAIL) return FAIL;
    return toKey(r);
}
function canInject(value, kp) {
    var ids = kp.split('.');
    ids.pop();
    for (var i = 0; i < ids.length; i++) {
        if (!isObj(value)) return false;
        if (!Object.prototype.hasOwnProperty.call(value, ids[i])) return true;
        value = value[ids[i]];
    }
    return isObj(value);
}
function inject(value, key, kp) {
    var ids = kp.split('.'), last = ids.pop();
    for (var i = 0; i < ids.length; i++) {
        if (!Object.prototype.hasOwnProperty.call(value, ids[i])) Object.defineProperty(value, ids[i], { value: {}, writable: true, enumerable: true, configurable: true });
        value = value[ids[i]];
    }
    Object.defineProperty(value, last, { value: keyValue(key), writable: true, enumerable: true, configurable: true });
}
function clone(v) { return global.structuredClone(v); }

/* ================================================================ IDBKeyRange */
var KR = new WeakMap();
function IDBKeyRange() { throw TE("Failed to construct 'IDBKeyRange': Illegal constructor"); }
function makeRange(lower, upper, lo, uo) {
    var r = Object.create(IDBKeyRange.prototype);
    KR.set(r, { lower: lower, upper: upper, lowerOpen: !!lo, upperOpen: !!uo });
    return r;
}
function kr(o) { var s = KR.get(o); if (!s) throw TE('Illegal invocation'); return s; }
function needKey(v, what) {
    var k = toKey(v);
    if (k === INVALID) throw DE('DataError', "Failed to execute '" + what + "': The parameter is not a valid key.");
    return k;
}
function inRange(r, k) {
    if (r.lower) { var c = cmp(r.lower, k); if (c > 0 || (c === 0 && r.lowerOpen)) return false; }
    if (r.upper) { var d = cmp(r.upper, k); if (d < 0 || (d === 0 && r.upperOpen)) return false; }
    return true;
}
function getters(proto, list) {
    Object.keys(list).forEach(function (k) {
        Object.defineProperty(proto, k, { get: Object.defineProperty(list[k], 'name', { value: 'get ' + k }), enumerable: true, configurable: true });
    });
}
function methods(o, list) {
    Object.keys(list).forEach(function (k) {
        var f = list[k][0];
        Object.defineProperty(f, 'name', { value: k });
        Object.defineProperty(f, 'length', { value: list[k][1] });
        Object.defineProperty(o, k, { value: f, writable: true, enumerable: true, configurable: true });
    });
}
function need(args, n, what) { if (args.length < n) throw TE("Failed to execute '" + what + "': " + n + ' argument' + (n > 1 ? 's' : '') + ' required, but only ' + args.length + ' present.'); }
getters(IDBKeyRange.prototype, {
    lower: function () { var s = kr(this); return s.lower ? keyValue(s.lower) : undefined; },
    upper: function () { var s = kr(this); return s.upper ? keyValue(s.upper) : undefined; },
    lowerOpen: function () { return kr(this).lowerOpen; },
    upperOpen: function () { return kr(this).upperOpen; }
});
methods(IDBKeyRange.prototype, { includes: [function (key) { var s = kr(this); need(arguments, 1, 'includes'); return inRange(s, needKey(key, 'includes')); }, 1] });
methods(IDBKeyRange, {
    only: [function (value) { need(arguments, 1, 'only'); var k = needKey(value, 'only'); return makeRange(k, k, false, false); }, 1],
    lowerBound: [function (lower, open) { need(arguments, 1, 'lowerBound'); return makeRange(needKey(lower, 'lowerBound'), null, !!open, true); }, 1],
    upperBound: [function (upper, open) { need(arguments, 1, 'upperBound'); return makeRange(null, needKey(upper, 'upperBound'), true, !!open); }, 1],
    bound: [function (lower, upper, lo, uo) {
        need(arguments, 2, 'bound');
        var l = needKey(lower, 'bound'), u = needKey(upper, 'bound');
        var c = cmp(l, u);
        if (c > 0 || (c === 0 && (lo || uo))) throw DE('DataError', "Failed to execute 'bound' on 'IDBKeyRange': The lower key is greater than the upper key.");
        return makeRange(l, u, !!lo, !!uo);
    }, 2]
});
/* (convert a value to a key range: null/undefined an unbounded one unless null is disallowed) */
function toRange(v, nullDisallowed, what) {
    if (isObj(v) && KR.has(v)) return KR.get(v);
    if (v === undefined || v === null) {
        if (nullDisallowed) throw DE('DataError', "Failed to execute '" + what + "': No key or key range specified.");
        return { lower: null, upper: null, lowerOpen: true, upperOpen: true };
    }
    var k = toKey(v);
    if (k === INVALID) throw DE('DataError', "Failed to execute '" + what + "': The parameter is not a valid key.");
    return { lower: k, upper: k, lowerOpen: false, upperOpen: false };
}

/* ================================================================ storage */
function storageRoot() {
    try { var t = global.top; if (t && t !== global && t.__cyberIDBStorage) return t.__cyberIDBStorage; } catch (e) { }
    if (!global.__cyberIDBStorage) Object.defineProperty(global, '__cyberIDBStorage', { value: {}, configurable: true });
    return global.__cyberIDBStorage;
}
function originDBs() {
    var root = storageRoot(), o;
    try { o = String(global.location.origin); } catch (e) { o = 'null'; }
    return root[o] || (root[o] = { dbs: new Map(), queues: new Map() });
}
/* sorted records: [{ k, v }] (a store's: k its key; an index's: k the index key, p the primary key) */
function lowerBoundIdx(list, key, pk) {
    var lo = 0, hi = list.length;
    while (lo < hi) {
        var mid = (lo + hi) >> 1, c = cmp(list[mid].k, key);
        if (c === 0 && pk) c = cmp(list[mid].p, pk);
        if (c < 0) lo = mid + 1; else hi = mid;
    }
    return lo;
}
function storeFind(store, key) {
    var i = lowerBoundIdx(store.records, key);
    return i < store.records.length && cmp(store.records[i].k, key) === 0 ? i : -1;
}

/* ================================================================ events */
var EVSTATE = new WeakMap();
function IDBVersionChangeEvent(type, init) {
    if (!new.target) throw TE("Failed to construct 'IDBVersionChangeEvent': Please use the 'new' operator");
    need(arguments, 1, 'IDBVersionChangeEvent');
    var e = Reflect.construct(Ev, [type, init], new.target);
    if (Object.getPrototypeOf(e) !== new.target.prototype) Object.setPrototypeOf(e, new.target.prototype);
    var ov = init && init.oldVersion !== undefined ? Number(init.oldVersion) : 0;
    var nv = init && init.newVersion !== undefined && init.newVersion !== null ? Number(init.newVersion) : null;
    EVSTATE.set(e, { oldVersion: ov, newVersion: nv });
    return e;
}
IDBVersionChangeEvent.prototype = Object.create(Ev.prototype, { constructor: { value: IDBVersionChangeEvent, writable: true, configurable: true } });
Object.setPrototypeOf(IDBVersionChangeEvent, Ev);
getters(IDBVersionChangeEvent.prototype, {
    oldVersion: function () { var s = EVSTATE.get(this); if (!s) throw TE('Illegal invocation'); return s.oldVersion; },
    newVersion: function () { var s = EVSTATE.get(this); if (!s) throw TE('Illegal invocation'); return s.newVersion; }
});
/* dispatch, noting whether a listener threw (its report reaches the global as an error event) */
function fire(target, ev) {
    var threw = false;
    var onErr = function (e) { if (e && e.target === global) threw = true; };
    try { global.addEventListener('error', onErr, true); } catch (e) { }
    try {
        if (global.__cyberDispatchTrusted) global.__cyberDispatchTrusted(target, ev);
        else target.dispatchEvent(ev);
        /* (the microtask checkpoint after the listeners, the transaction still active: promise reactions to the request run now, as after a callback from the event loop) */
        if (microtasks) microtasks();
    } finally { try { global.removeEventListener('error', onErr, true); } catch (e) { } }
    return threw;
}
/* (on<type>: the dispatch calls the handler stored here, as for any event target, dom_events.js) */
function isIDBTarget(o) { return RQ.has(o) || DB.has(o) || TX.has(o); }
function handlerAttrs(proto, names) {
    names.forEach(function (n) {
        var key = Symbol(n);
        Object.defineProperty(proto, 'on' + n, { enumerable: true, configurable: true,
            get: Object.defineProperty(function () { if (!isIDBTarget(this)) throw TE('Illegal invocation'); var h = this[key]; return h === undefined ? null : h; }, 'name', { value: 'get on' + n }),
            set: Object.defineProperty(function (v) {
                if (!isIDBTarget(this)) throw TE('Illegal invocation');
                Object.defineProperty(this, key, { value: typeof v === 'function' || isObj(v) ? v : null, writable: true, configurable: true });
            }, 'name', { value: 'set on' + n }) });
    });
}
function newTarget(C) { return Reflect.construct(ET, [], C); }

/* ================================================================ requests */
var RQ = new WeakMap();
function IDBRequest() { throw TE("Failed to construct 'IDBRequest': Illegal constructor"); }
IDBRequest.prototype = Object.create(ET.prototype, { constructor: { value: IDBRequest, writable: true, configurable: true } });
Object.setPrototypeOf(IDBRequest, ET);
function IDBOpenDBRequest() { throw TE("Failed to construct 'IDBOpenDBRequest': Illegal constructor"); }
IDBOpenDBRequest.prototype = Object.create(IDBRequest.prototype, { constructor: { value: IDBOpenDBRequest, writable: true, configurable: true } });
Object.setPrototypeOf(IDBOpenDBRequest, IDBRequest);
function rq(o) { var s = RQ.get(o); if (!s) throw TE('Illegal invocation'); return s; }
function newRequest(source, tx, open) {
    var r = newTarget(open ? IDBOpenDBRequest : IDBRequest);
    RQ.set(r, { source: source, tx: tx, done: false, result: undefined, error: null });
    Object.defineProperty(r, '__cyberParentTarget', { value: function () { var s = RQ.get(r); return s.tx ? s.tx.obj : null; } });
    return r;
}
getters(IDBRequest.prototype, {
    result: function () { var s = rq(this); if (!s.done) throw DE('InvalidStateError', "Failed to read the 'result' property from 'IDBRequest': The request has not finished."); return s.result; },
    error: function () { var s = rq(this); if (!s.done) throw DE('InvalidStateError', "Failed to read the 'error' property from 'IDBRequest': The request has not finished."); return s.error; },
    source: function () { var s = rq(this); return s.source; },
    transaction: function () { var s = rq(this); return s.tx ? s.tx.obj : null; },
    readyState: function () { return rq(this).done ? 'done' : 'pending'; }
});
handlerAttrs(IDBRequest.prototype, ['success', 'error']);
handlerAttrs(IDBOpenDBRequest.prototype, ['blocked', 'upgradeneeded']);

/* ================================================================ DOMStringList */
function stringList(arr) {
    arr = arr.slice().sort(function (a, b) { return a < b ? -1 : a > b ? 1 : 0; });
    if (global.__cyberStringList) return global.__cyberStringList(arr);
    var o = arr.slice();
    o.item = function (i) { return i < arr.length ? arr[i] : null; };
    o.contains = function (s) { return arr.indexOf(String(s)) >= 0; };
    return o;
}

/* ================================================================ databases, connections */
var DB = new WeakMap(), TX = new WeakMap(), OS = new WeakMap(), IX = new WeakMap(), CU = new WeakMap();
function IDBDatabase() { throw TE("Failed to construct 'IDBDatabase': Illegal constructor"); }
IDBDatabase.prototype = Object.create(ET.prototype, { constructor: { value: IDBDatabase, writable: true, configurable: true } });
Object.setPrototypeOf(IDBDatabase, ET);
function cx(o) { var s = DB.get(o); if (!s) throw TE('Illegal invocation'); return s; }
function newConnection(db) {
    var c = newTarget(IDBDatabase);
    var s = { db: db, obj: c, version: db.version, closePending: false, closed: false, txs: [], upgrade: null,
              storeNames: Array.from(db.stores.keys()) };
    DB.set(c, s);
    db.connections.push(s);
    return s;
}
getters(IDBDatabase.prototype, {
    name: function () { return cx(this).db.name; },
    version: function () { return cx(this).version; },
    objectStoreNames: function () { var s = cx(this); return stringList(s.storeNames); }
});
handlerAttrs(IDBDatabase.prototype, ['abort', 'close', 'error', 'versionchange']);
function connectionClosed(c) {
    if (c.closed) return;
    if (c.txs.some(function (t) { return t.state !== 'finished'; })) return;
    c.closed = true;
    var i = c.db.connections.indexOf(c);
    if (i >= 0) c.db.connections.splice(i, 1);
    later(function () { runQueue(c.db.name); });
}
methods(IDBDatabase.prototype, {
    close: [function () { var c = cx(this); c.closePending = true; connectionClosed(c); }, 0],
    createObjectStore: [function (name, options) {
        var c = cx(this);
        need(arguments, 1, 'createObjectStore');
        name = String(name);
        var kp = null, ai = false;
        if (options !== undefined && options !== null) {
            if (!isObj(options)) throw TE("Failed to execute 'createObjectStore' on 'IDBDatabase': The provided value is not of type 'IDBObjectStoreParameters'.");
            ai = !!options.autoIncrement;
            if (options.keyPath !== undefined && options.keyPath !== null) kp = convertKeyPath(options.keyPath);
        }
        var tx = c.upgrade;
        if (!tx || tx.state === 'finished') throw DE('InvalidStateError', "Failed to execute 'createObjectStore' on 'IDBDatabase': The database is not running a version change transaction.");
        if (tx.state !== 'active') throw DE('TransactionInactiveError', "Failed to execute 'createObjectStore' on 'IDBDatabase': The transaction is not active.");
        if (kp !== null && !validKeyPath(kp)) throw DE('SyntaxError', "Failed to execute 'createObjectStore' on 'IDBDatabase': The keyPath option is not a valid key path.");
        if (c.db.stores.has(name)) throw DE('ConstraintError', "Failed to execute 'createObjectStore' on 'IDBDatabase': An object store with the specified name already exists.");
        if (ai && (kp === '' || Array.isArray(kp))) throw DE('InvalidAccessError', "Failed to execute 'createObjectStore' on 'IDBDatabase': The autoIncrement option was set but the keyPath option was empty or an array.");
        var store = { name: name, keyPath: kp, autoIncrement: ai, current: 1, records: [], indexes: new Map(), deleted: false };
        c.db.stores.set(name, store);
        c.storeNames.push(name);
        tx.scope.push(store);
        tx.undo.push(function () {
            store.deleted = true;
            c.db.stores.delete(name);
        });
        return storeHandle(tx, store);
    }, 1],
    deleteObjectStore: [function (name) {
        var c = cx(this);
        need(arguments, 1, 'deleteObjectStore');
        name = String(name);
        var tx = c.upgrade;
        if (!tx || tx.state === 'finished') throw DE('InvalidStateError', "Failed to execute 'deleteObjectStore' on 'IDBDatabase': The database is not running a version change transaction.");
        if (tx.state !== 'active') throw DE('TransactionInactiveError', "Failed to execute 'deleteObjectStore' on 'IDBDatabase': The transaction is not active.");
        var store = c.db.stores.get(name);
        if (!store) throw DE('NotFoundError', "Failed to execute 'deleteObjectStore' on 'IDBDatabase': The specified object store was not found.");
        c.db.stores.delete(name);
        c.storeNames.splice(c.storeNames.indexOf(name), 1);
        store.deleted = true;
        var h = tx.handles.get(store);
        if (h) { var hs = OS.get(h); hs.indexHandles.forEach(function (ih, ix) { ix.deleted = true; }); }
        tx.undo.push(function () { store.deleted = false; c.db.stores.set(name, store); });
    }, 1],
    transaction: [function (storeNames, mode, options) {
        var c = cx(this);
        need(arguments, 1, 'transaction');
        var names;
        if (isObj(storeNames) && typeof storeNames[Symbol.iterator] === 'function') names = Array.from(storeNames, String);
        else names = [String(storeNames)];
        if (mode !== undefined) mode = String(mode);
        else mode = 'readonly';
        if (['readonly', 'readwrite', 'versionchange'].indexOf(mode) < 0) throw TE("Failed to execute 'transaction' on 'IDBDatabase': The provided value '" + mode + "' is not a valid enum value of type IDBTransactionMode.");
        var dur = 'default';
        if (options !== undefined && options !== null) {
            if (options.durability !== undefined) {
                dur = String(options.durability);
                if (['default', 'strict', 'relaxed'].indexOf(dur) < 0) throw TE("Failed to execute 'transaction' on 'IDBDatabase': The provided value '" + dur + "' is not a valid enum value of type IDBTransactionDurability.");
            }
        }
        if (c.upgrade && c.upgrade.state !== 'finished') throw DE('InvalidStateError', "Failed to execute 'transaction' on 'IDBDatabase': A version change transaction is running.");
        if (c.closePending) throw DE('InvalidStateError', "Failed to execute 'transaction' on 'IDBDatabase': The database connection is closing.");
        var scope = [];
        for (var i = 0; i < names.length; i++) {
            var st = c.db.stores.get(names[i]);
            if (!st || c.storeNames.indexOf(names[i]) < 0) throw DE('NotFoundError', "Failed to execute 'transaction' on 'IDBDatabase': One of the specified object stores was not found.");
            if (scope.indexOf(st) < 0) scope.push(st);
        }
        if (!scope.length) throw DE('InvalidAccessError', "Failed to execute 'transaction' on 'IDBDatabase': The storeNames parameter was empty.");
        if (mode !== 'readonly' && mode !== 'readwrite') throw TE("Failed to execute 'transaction' on 'IDBDatabase': The mode provided ('" + mode + "') is not one of 'readonly' or 'readwrite'.");
        return newTransaction(c, scope, mode, dur).obj;
    }, 1]
});
Object.defineProperty(IDBDatabase.prototype, '__cyberParentTarget', { value: function () { return null; } });

/* ================================================================ transactions */
function IDBTransaction() { throw TE("Failed to construct 'IDBTransaction': Illegal constructor"); }
IDBTransaction.prototype = Object.create(ET.prototype, { constructor: { value: IDBTransaction, writable: true, configurable: true } });
Object.setPrototypeOf(IDBTransaction, ET);
function tx_(o) { var s = TX.get(o); if (!s) throw TE('Illegal invocation'); return s; }
var allTxs = [];
function newTransaction(c, scope, mode, dur) {
    var t = newTarget(IDBTransaction);
    var s = { obj: t, conn: c, scope: scope, mode: mode, durability: dur, state: 'active', started: false, requests: [], queue: [],
              undo: [], error: null, handles: new Map(), processing: false, commitRequested: false, aborted: false };
    TX.set(t, s);
    Object.defineProperty(t, '__cyberParentTarget', { value: function () { return c.obj; } });
    c.txs.push(s);
    allTxs.push(s);
    /* (inactive when the task that made it is done) */
    later(function () { if (s.state === 'active') s.state = 'inactive'; schedule(s); });
    later(function () { tryStart(); });
    return s;
}
function overlaps(a, b) { return a.scope.some(function (x) { return b.scope.indexOf(x) >= 0; }); }
function tryStart() {
    for (var i = 0; i < allTxs.length; i++) {
        var t = allTxs[i];
        if (t.started || t.state === 'finished') continue;
        var blocked = false;
        for (var j = 0; j < i; j++) {
            var u = allTxs[j];
            if (u.state === 'finished' || u.conn.db !== t.conn.db) continue;
            if (!overlaps(u, t)) continue;
            if (u.mode === 'readonly' && t.mode === 'readonly') continue;
            blocked = true;
            break;
        }
        if (!blocked) { t.started = true; schedule(t); }
    }
}
function schedule(t) {
    if (t.processing || t.state === 'finished') return;
    t.processing = true;
    later(function () { t.processing = false; step(t); });
}
function step(t) {
    if (t.state === 'finished' || !t.started) return;
    if (t.queue.length) {
        var op = t.queue.shift();
        runOp(t, op);
        schedule(t);
        return;
    }
    if ((t.state === 'inactive' || t.commitRequested) && t.requests.every(function (r) { return RQ.get(r).done; })) commit(t);
}
function runOp(t, op) {
    /* (the engine's own step, in the requests' order: no request, no events) */
    if (op.internal) { try { op.run(); } catch (e) { } return; }
    var rs = RQ.get(op.request);
    var result, error = null;
    try { result = op.run(); } catch (e) { error = e; }
    if (t.state === 'finished') return;
    rs.done = true;
    if (error) {
        rs.result = undefined;
        rs.error = error;
        fireError(t, op.request, error);
    } else {
        rs.result = result;
        rs.error = null;
        fireSuccess(t, op.request);
    }
}
function fireSuccess(t, request) {
    var was = t.state;
    if (t.state === 'inactive') t.state = 'active';
    var ev = new Ev('success', { bubbles: false, cancelable: false });
    var threw = fire(request, ev);
    if (t.state === 'active') t.state = was === 'committing' ? 'committing' : 'inactive';
    if (threw && t.state !== 'finished') abortTx(t, DE('AbortError', 'An event handler threw.'));
}
function fireError(t, request, error) {
    var was = t.state;
    if (t.state === 'inactive') t.state = 'active';
    var ev = new Ev('error', { bubbles: true, cancelable: true });
    var threw = fire(request, ev);
    if (t.state === 'active') t.state = was === 'committing' ? 'committing' : 'inactive';
    if (t.state === 'finished') return;
    if (threw) abortTx(t, DE('AbortError', 'An event handler threw.'));
    else if (!ev.defaultPrevented) abortTx(t, error);
}
function commit(t) {
    if (t.state === 'finished') return;
    t.state = 'finished';
    finishTx(t);
    var ev = new Ev('complete', { bubbles: false, cancelable: false });
    fire(t.obj, ev);
    if (t.onDone) t.onDone(false);
    connectionClosed(t.conn);
}
function finishTx(t) {
    var i = allTxs.indexOf(t);
    if (i >= 0) allTxs.splice(i, 1);
    later(tryStart);
}
function abortTx(t, error) {
    if (t.state === 'finished') return;
    var wasUpgrade = t.mode === 'versionchange';
    for (var i = t.undo.length - 1; i >= 0; i--) { try { t.undo[i](); } catch (e) { } }
    t.undo = [];
    t.error = error || null;
    t.state = 'finished';
    t.aborted = true;
    t.queue = [];
    finishTx(t);
    if (wasUpgrade) {
        var c = t.conn;
        c.version = t.oldVersion;
        c.db.version = t.oldVersion;
        c.storeNames = t.oldStoreNames.slice();
        if (t.oldVersion === 0 && t.dbCreated) c.db.removed = true;
    }
    var pending = t.requests.filter(function (r) { return !RQ.get(r).done; });
    later(function () {
        pending.forEach(function (r) {
            var rs = RQ.get(r);
            rs.done = true;
            rs.result = undefined;
            rs.error = DE('AbortError', 'The transaction was aborted.');
            fire(r, new Ev('error', { bubbles: true, cancelable: true }));
        });
        fire(t.obj, new Ev('abort', { bubbles: true, cancelable: false }));
        if (t.onDone) t.onDone(true);
        connectionClosed(t.conn);
    });
}
getters(IDBTransaction.prototype, {
    objectStoreNames: function () {
        var t = tx_(this);
        if (t.mode === 'versionchange') return stringList(t.conn.storeNames);
        return stringList(t.scope.map(function (s) { return s.name; }));
    },
    mode: function () { return tx_(this).mode; },
    durability: function () { return tx_(this).durability; },
    db: function () { return tx_(this).conn.obj; },
    error: function () { return tx_(this).error; }
});
handlerAttrs(IDBTransaction.prototype, ['abort', 'complete', 'error']);
methods(IDBTransaction.prototype, {
    objectStore: [function (name) {
        var t = tx_(this);
        need(arguments, 1, 'objectStore');
        name = String(name);
        if (t.state === 'finished') throw DE('InvalidStateError', "Failed to execute 'objectStore' on 'IDBTransaction': The transaction has finished.");
        var store = null;
        for (var i = 0; i < t.scope.length; i++) if (t.scope[i].name === name && !t.scope[i].deleted) store = t.scope[i];
        if (!store) throw DE('NotFoundError', "Failed to execute 'objectStore' on 'IDBTransaction': The specified object store was not found.");
        return storeHandle(t, store);
    }, 1],
    abort: [function () {
        var t = tx_(this);
        if (t.state === 'finished' || t.state === 'committing') throw DE('InvalidStateError', "Failed to execute 'abort' on 'IDBTransaction': The transaction has finished.");
        abortTx(t, null);
    }, 0],
    commit: [function () {
        var t = tx_(this);
        if (t.state !== 'active') throw DE('InvalidStateError', "Failed to execute 'commit' on 'IDBTransaction': The transaction is not active.");
        t.state = 'committing';
        t.commitRequested = true;
        schedule(t);
    }, 0]
});
function checkActive(t, what) {
    if (t.state !== 'active') throw DE('TransactionInactiveError', "Failed to execute '" + what + "': The transaction is not active.");
}
function addRequest(t, source, run) {
    var r = newRequest(source, t, false);
    t.requests.push(r);
    t.queue.push({ request: r, run: run });
    schedule(t);
    return r;
}

/* ================================================================ object stores */
function IDBObjectStore() { throw TE("Failed to construct 'IDBObjectStore': Illegal constructor"); }
function os(o) { var s = OS.get(o); if (!s) throw TE('Illegal invocation'); return s; }
function storeHandle(t, store) {
    var h = t.handles.get(store);
    if (h) return h;
    h = Object.create(IDBObjectStore.prototype);
    OS.set(h, { tx: t, store: store, indexHandles: new Map(), kpObj: undefined, name: store.name });
    t.handles.set(store, h);
    return h;
}
function storeChecks(s, what, write) {
    if (s.store.deleted) throw DE('InvalidStateError', "Failed to execute '" + what + "' on 'IDBObjectStore': The object store has been deleted.");
    checkActive(s.tx, what);
    if (write && s.tx.mode === 'readonly') throw DE('ReadOnlyError', "Failed to execute '" + what + "' on 'IDBObjectStore': The transaction is read-only.");
}
function kpValue(kp) { return kp === null ? null : Array.isArray(kp) ? kp.slice() : kp; }
/* index keys a value gives an index: [] when none */
function indexKeys(index, value) {
    var k = evalKeyPath(value, index.keyPath);
    if (k === FAIL || k === INVALID) {
        if (k === INVALID && index.multiEntry) {
            var raw = evalKeyPathRaw(value, index.keyPath);
            if (Array.isArray(raw)) k = { t: 5, v: [] };
            else return [];
        } else return [];
    }
    if (index.multiEntry && k.t === 5) {
        var raw2 = evalKeyPathRaw(value, index.keyPath), out = [];
        for (var i = 0; i < raw2.length; i++) {
            var sk = toKey(raw2[i]);
            if (sk === INVALID) continue;
            if (!out.some(function (x) { return cmp(x, sk) === 0; })) out.push(sk);
        }
        return out;
    }
    return [k];
}
function storeRecord(t, store, value, key, noOverwrite) {
    if (store.autoIncrement) {
        if (!key) {
            if (store.current > 9007199254740992) throw DE('ConstraintError', 'The key generator has reached its maximum.');
            key = { t: 1, v: store.current };
            var oldCur = store.current;
            store.current++;
            t.undo.push(function () { store.current = oldCur; });
            if (store.keyPath !== null) inject(value, key, store.keyPath);
        } else if (key.t === 1 && key.v >= store.current) {
            var prev = store.current;
            var nv = Math.floor(Math.min(key.v, 9007199254740992));
            store.current = nv >= 9007199254740992 ? Infinity : nv + 1;
            t.undo.push(function () { store.current = prev; });
        }
    }
    var at = storeFind(store, key);
    if (at >= 0 && noOverwrite) throw DE('ConstraintError', 'A record with the specified key already exists.');
    /* (the indexes' keys checked before anything changes) */
    var ikeys = [];
    store.indexes.forEach(function (index) {
        var ks = indexKeys(index, value);
        if (index.unique && !index.populating) ks.forEach(function (ik) {
            var i = lowerBoundIdx(index.records, ik);
            for (; i < index.records.length && cmp(index.records[i].k, ik) === 0; i++)
                if (cmp(index.records[i].p, key) !== 0) throw DE('ConstraintError', 'Unable to add key to index: at least one key does not satisfy the uniqueness requirements.');
        });
        ikeys.push([index, ks]);
    });
    if (at >= 0) deleteRecordAt(t, store, at);
    var rec = { k: key, v: value };
    var pos = lowerBoundIdx(store.records, key);
    store.records.splice(pos, 0, rec);
    t.undo.push(function () { var i = storeFind(store, key); if (i >= 0 && store.records[i] === rec) store.records.splice(i, 1); });
    ikeys.forEach(function (p) {
        var index = p[0];
        p[1].forEach(function (ik) {
            var ir = { k: ik, p: key };
            index.records.splice(lowerBoundIdx(index.records, ik, key), 0, ir);
            t.undo.push(function () { var j = index.records.indexOf(ir); if (j >= 0) index.records.splice(j, 1); });
        });
    });
    return key;
}
function deleteRecordAt(t, store, at) {
    var rec = store.records[at];
    store.records.splice(at, 1);
    t.undo.push(function () { store.records.splice(lowerBoundIdx(store.records, rec.k), 0, rec); });
    store.indexes.forEach(function (index) {
        for (var i = index.records.length - 1; i >= 0; i--) {
            if (cmp(index.records[i].p, rec.k) === 0) {
                var ir = index.records[i];
                index.records.splice(i, 1);
                t.undo.push(function () { index.records.splice(lowerBoundIdx(index.records, ir.k, ir.p), 0, ir); });
            }
        }
    });
}
function deleteRange(t, store, range) {
    for (var i = store.records.length - 1; i >= 0; i--) if (inRange(range, store.records[i].k)) deleteRecordAt(t, store, i);
}
function putOrAdd(self, value, key, noOverwrite, what) {
    var s = os(this_(self));
    storeChecks(s, what, true);
    var store = s.store, k = null;
    if (store.keyPath !== null && key !== undefined) throw DE('DataError', "Failed to execute '" + what + "' on 'IDBObjectStore': The object store uses in-line keys and the key parameter was provided.");
    if (store.keyPath === null && !store.autoIncrement && key === undefined) throw DE('DataError', "Failed to execute '" + what + "' on 'IDBObjectStore': The object store uses out-of-line keys and has no key generator and the key parameter was not provided.");
    if (key !== undefined) {
        k = toKey(key);
        if (k === INVALID) throw DE('DataError', "Failed to execute '" + what + "' on 'IDBObjectStore': The parameter is not a valid key.");
    }
    var t = s.tx;
    var was = t.state;
    t.state = 'inactive';
    var cl;
    try { cl = clone(value); } finally { if (t.state === 'inactive') t.state = was; }
    if (store.keyPath !== null) {
        var kk = evalKeyPath(cl, store.keyPath);
        if (kk === INVALID) throw DE('DataError', "Failed to execute '" + what + "' on 'IDBObjectStore': Evaluating the object store's key path yielded a value that is not a valid key.");
        if (kk === FAIL) {
            if (!store.autoIncrement) throw DE('DataError', "Failed to execute '" + what + "' on 'IDBObjectStore': Evaluating the object store's key path did not yield a value.");
            if (!canInject(cl, store.keyPath)) throw DE('DataError', "Failed to execute '" + what + "' on 'IDBObjectStore': A generated key could not be inserted into the value.");
        } else k = kk;
    }
    /* (queued before its store was deleted: it still runs, as browsers do; the record goes with the store) */
    return addRequest(t, self, function () {
        return keyValue(storeRecord(t, store, cl, k, noOverwrite));
    });
}
function this_(o) { return o; }
function countOf(list, range) { var n = 0; for (var i = 0; i < list.length; i++) if (inRange(range, list[i].k)) n++; return n; }
function enforceCount(c) {
    if (c === undefined) return 0;
    var n = Number(c);
    if (!isFinite(n)) throw TE("Value is not of type 'unsigned long'.");
    n = Math.trunc(n);
    if (n < 0 || n > 4294967295) throw TE("Value is outside the 'unsigned long' value range.");
    return n;
}
function isOptionsDict(q) {
    return isObj(q) && !KR.has(q) && toKey(q) === INVALID && !isDate(q) && !isBuffer(q) && !Array.isArray(q);
}
function getAllArgs(q, count, what) {
    var dir = 'next';
    if (isOptionsDict(q)) {
        var o = q;
        q = o.query;
        count = o.count;
        if (o.direction !== undefined) {
            dir = String(o.direction);
            if (['next', 'nextunique', 'prev', 'prevunique'].indexOf(dir) < 0) throw TE("Failed to execute '" + what + "': invalid direction");
        }
    }
    return { range: toRange(q, false, what), count: enforceCount(count), dir: dir };
}
methods(IDBObjectStore.prototype, {
    put: [function (value, key) { need(arguments, 1, 'put'); return putOrAdd(this, value, key, false, 'put'); }, 1],
    add: [function (value, key) { need(arguments, 1, 'add'); return putOrAdd(this, value, key, true, 'add'); }, 1],
    'delete': [function (query) {
        var s = os(this); need(arguments, 1, 'delete');
        storeChecks(s, 'delete', true);
        var range = toRange(query, true, 'delete'), store = s.store, t = s.tx;
        return addRequest(t, this, function () { deleteRange(t, store, range); return undefined; });
    }, 1],
    clear: [function () {
        var s = os(this);
        storeChecks(s, 'clear', true);
        var store = s.store, t = s.tx;
        return addRequest(t, this, function () { deleteRange(t, store, { lower: null, upper: null }); return undefined; });
    }, 0],
    get: [function (query) {
        var s = os(this); need(arguments, 1, 'get');
        storeChecks(s, 'get', false);
        var range = toRange(query, true, 'get'), store = s.store;
        return addRequest(s.tx, this, function () {
            for (var i = 0; i < store.records.length; i++) if (inRange(range, store.records[i].k)) return clone(store.records[i].v);
            return undefined;
        });
    }, 1],
    getKey: [function (query) {
        var s = os(this); need(arguments, 1, 'getKey');
        storeChecks(s, 'getKey', false);
        var range = toRange(query, true, 'getKey'), store = s.store;
        return addRequest(s.tx, this, function () {
            for (var i = 0; i < store.records.length; i++) if (inRange(range, store.records[i].k)) return keyValue(store.records[i].k);
            return undefined;
        });
    }, 1],
    getAll: [function (query, count) {
        var s = os(this);
        storeChecks(s, 'getAll', false);
        var a = getAllArgs(query, count, 'getAll'), store = s.store;
        return addRequest(s.tx, this, function () { return collect(store.records, a, function (r) { return clone(r.v); }); });
    }, 0],
    getAllKeys: [function (query, count) {
        var s = os(this);
        storeChecks(s, 'getAllKeys', false);
        var a = getAllArgs(query, count, 'getAllKeys'), store = s.store;
        return addRequest(s.tx, this, function () { return collect(store.records, a, function (r) { return keyValue(r.k); }); });
    }, 0],
    getAllRecords: [function (options) {
        var s = os(this);
        storeChecks(s, 'getAllRecords', false);
        var a = getAllArgs(options && isObj(options) ? options : {}, undefined, 'getAllRecords'), store = s.store;
        return addRequest(s.tx, this, function () { return collect(store.records, a, function (r) { return makeRecord(r.k, r.k, clone(r.v)); }); });
    }, 0],
    count: [function (query) {
        var s = os(this);
        storeChecks(s, 'count', false);
        var range = toRange(query, false, 'count'), store = s.store;
        return addRequest(s.tx, this, function () { return countOf(store.records, range); });
    }, 0],
    openCursor: [function (query, direction) { return openCursor(this, os(this), query, direction, false, 'openCursor'); }, 0],
    openKeyCursor: [function (query, direction) { return openCursor(this, os(this), query, direction, true, 'openKeyCursor'); }, 0],
    index: [function (name) {
        var s = os(this);
        need(arguments, 1, 'index');
        name = String(name);
        if (s.store.deleted) throw DE('InvalidStateError', "Failed to execute 'index' on 'IDBObjectStore': The object store has been deleted.");
        if (s.tx.state === 'finished') throw DE('InvalidStateError', "Failed to execute 'index' on 'IDBObjectStore': The transaction has finished.");
        var index = s.store.indexes.get(name);
        if (!index) throw DE('NotFoundError', "Failed to execute 'index' on 'IDBObjectStore': The specified index was not found.");
        return indexHandle(this, s, index);
    }, 1],
    createIndex: [function (name, keyPath, options) {
        var s = os(this);
        need(arguments, 2, 'createIndex');
        name = String(name);
        var kp = convertKeyPath(keyPath);
        var unique = !!(options && options.unique), multi = !!(options && options.multiEntry);
        var t = s.tx;
        if (t.mode !== 'versionchange') throw DE('InvalidStateError', "Failed to execute 'createIndex' on 'IDBObjectStore': The database is not running a version change transaction.");
        if (s.store.deleted) throw DE('InvalidStateError', "Failed to execute 'createIndex' on 'IDBObjectStore': The object store has been deleted.");
        checkActive(t, 'createIndex');
        if (s.store.indexes.has(name)) throw DE('ConstraintError', "Failed to execute 'createIndex' on 'IDBObjectStore': An index with the specified name already exists.");
        if (!validKeyPath(kp)) throw DE('SyntaxError', "Failed to execute 'createIndex' on 'IDBObjectStore': The keyPath argument contains an invalid key path.");
        if (multi && Array.isArray(kp)) throw DE('InvalidAccessError', "Failed to execute 'createIndex' on 'IDBObjectStore': The keyPath argument was an array and the multiEntry option is true.");
        var index = { name: name, keyPath: kp, unique: unique, multiEntry: multi, records: [], deleted: false, store: s.store };
        /* (populated from the store's records: those the requests queued before it have written too, IndexedDB
         * "createIndex" step 11 runs after them; a uniqueness violation aborts the transaction) */
        var populate = function () {
            var violated = false;
            index.records = [];
            index.store.records.forEach(function (rec) {
                indexKeys(index, rec.v).forEach(function (ik) {
                    if (unique && index.records.some(function (x) { return cmp(x.k, ik) === 0; })) violated = true;
                    index.records.splice(lowerBoundIdx(index.records, ik, rec.k), 0, { k: ik, p: rec.k });
                });
            });
            index.populating = false;
            return violated;
        };
        var store = s.store;
        if (t.queue.length) {
            index.populating = true;
            t.queue.push({ internal: true, run: function () {
                if (index.deleted || t.state === 'finished') return;
                if (populate()) abortTx(t, DE('ConstraintError', 'Unable to create index: the uniqueness requirement was not met.'));
            } });
            schedule(t);
        } else if (populate()) later(function () { abortTx(t, DE('ConstraintError', 'Unable to create index: the uniqueness requirement was not met.')); });
        s.store.indexes.set(name, index);
        t.undo.push(function () { index.deleted = true; store.indexes.delete(name); });
        return indexHandle(this, s, index);
    }, 2],
    deleteIndex: [function (name) {
        var s = os(this);
        need(arguments, 1, 'deleteIndex');
        name = String(name);
        var t = s.tx;
        if (t.mode !== 'versionchange') throw DE('InvalidStateError', "Failed to execute 'deleteIndex' on 'IDBObjectStore': The database is not running a version change transaction.");
        if (s.store.deleted) throw DE('InvalidStateError', "Failed to execute 'deleteIndex' on 'IDBObjectStore': The object store has been deleted.");
        checkActive(t, 'deleteIndex');
        var index = s.store.indexes.get(name);
        if (!index) throw DE('NotFoundError', "Failed to execute 'deleteIndex' on 'IDBObjectStore': The specified index was not found.");
        s.store.indexes.delete(name);
        index.deleted = true;
        var store = s.store;
        t.undo.push(function () { index.deleted = false; store.indexes.set(name, index); });
    }, 1]
});
function collect(list, a, map) {
    var out = [], items = list.filter(function (r) { return inRange(a.range, r.k); });
    if (a.dir === 'prev' || a.dir === 'prevunique') items.reverse();
    if (a.dir === 'nextunique' || a.dir === 'prevunique') {
        var seen = [];
        items = items.filter(function (r) {
            if (seen.length && cmp(seen[seen.length - 1], r.k) === 0) return false;
            seen.push(r.k);
            return true;
        });
    }
    for (var i = 0; i < items.length && (!a.count || out.length < a.count); i++) out.push(map(items[i]));
    return out;
}
function makeRecord(key, pk, value) {
    var r = Object.create(IDBRecord.prototype);
    RECS.set(r, { key: keyValue(key), primaryKey: keyValue(pk), value: value });
    return r;
}
var RECS = new WeakMap();
function IDBRecord() { throw TE("Failed to construct 'IDBRecord': Illegal constructor"); }
getters(IDBRecord.prototype, {
    key: function () { var s = RECS.get(this); if (!s) throw TE('Illegal invocation'); return s.key; },
    primaryKey: function () { var s = RECS.get(this); if (!s) throw TE('Illegal invocation'); return s.primaryKey; },
    value: function () { var s = RECS.get(this); if (!s) throw TE('Illegal invocation'); return s.value; }
});
getters(IDBObjectStore.prototype, {
    keyPath: function () { var s = os(this); if (s.kpObj === undefined) s.kpObj = kpValue(s.store.keyPath); return s.kpObj; },
    indexNames: function () { var s = os(this); return stringList(Array.from(s.store.indexes.keys())); },
    transaction: function () { return os(this).tx.obj; },
    autoIncrement: function () { return os(this).store.autoIncrement; }
});
Object.defineProperty(IDBObjectStore.prototype, 'name', { enumerable: true, configurable: true,
    get: Object.defineProperty(function () { return os(this).store.name; }, 'name', { value: 'get name' }),
    set: Object.defineProperty(function (v) {
        var s = os(this);
        v = String(v);
        var t = s.tx, store = s.store;
        if (t.mode !== 'versionchange') throw DE('InvalidStateError', "Failed to set the 'name' property on 'IDBObjectStore': The database is not running a version change transaction.");
        if (store.deleted) throw DE('InvalidStateError', "Failed to set the 'name' property on 'IDBObjectStore': The object store has been deleted.");
        checkActive(t, 'name');
        if (store.name === v) return;
        var db = t.conn.db;
        if (db.stores.has(v)) throw DE('ConstraintError', "Failed to set the 'name' property on 'IDBObjectStore': An object store with the specified name already exists.");
        var old = store.name, c = t.conn;
        db.stores.delete(old); db.stores.set(v, store); store.name = v;
        c.storeNames[c.storeNames.indexOf(old)] = v;
        t.undo.push(function () { db.stores.delete(v); db.stores.set(old, store); store.name = old; var i = c.storeNames.indexOf(v); if (i >= 0) c.storeNames[i] = old; });
    }, 'name', { value: 'set name' }) });

/* ================================================================ indexes */
function IDBIndex() { throw TE("Failed to construct 'IDBIndex': Illegal constructor"); }
function ix(o) { var s = IX.get(o); if (!s) throw TE('Illegal invocation'); return s; }
function indexHandle(storeObj, s, index) {
    var h = s.indexHandles.get(index);
    if (h) return h;
    h = Object.create(IDBIndex.prototype);
    IX.set(h, { storeObj: storeObj, os: s, index: index, kpObj: undefined });
    s.indexHandles.set(index, h);
    return h;
}
function indexChecks(x, what) {
    if (x.index.deleted || x.os.store.deleted) throw DE('InvalidStateError', "Failed to execute '" + what + "' on 'IDBIndex': The index or its object store has been deleted.");
    checkActive(x.os.tx, what);
}
function valueOf(store, pk) { var i = storeFind(store, pk); return i >= 0 ? store.records[i].v : undefined; }
methods(IDBIndex.prototype, {
    get: [function (query) {
        var x = ix(this); need(arguments, 1, 'get');
        indexChecks(x, 'get');
        var range = toRange(query, true, 'get'), index = x.index, store = x.os.store;
        return addRequest(x.os.tx, this, function () {
            for (var i = 0; i < index.records.length; i++) if (inRange(range, index.records[i].k)) return clone(valueOf(store, index.records[i].p));
            return undefined;
        });
    }, 1],
    getKey: [function (query) {
        var x = ix(this); need(arguments, 1, 'getKey');
        indexChecks(x, 'getKey');
        var range = toRange(query, true, 'getKey'), index = x.index;
        return addRequest(x.os.tx, this, function () {
            for (var i = 0; i < index.records.length; i++) if (inRange(range, index.records[i].k)) return keyValue(index.records[i].p);
            return undefined;
        });
    }, 1],
    getAll: [function (query, count) {
        var x = ix(this);
        indexChecks(x, 'getAll');
        var a = getAllArgs(query, count, 'getAll'), index = x.index, store = x.os.store;
        return addRequest(x.os.tx, this, function () { return collectIndex(index.records, a, function (r) { return clone(valueOf(store, r.p)); }); });
    }, 0],
    getAllKeys: [function (query, count) {
        var x = ix(this);
        indexChecks(x, 'getAllKeys');
        var a = getAllArgs(query, count, 'getAllKeys'), index = x.index;
        return addRequest(x.os.tx, this, function () { return collectIndex(index.records, a, function (r) { return keyValue(r.p); }); });
    }, 0],
    getAllRecords: [function (options) {
        var x = ix(this);
        indexChecks(x, 'getAllRecords');
        var a = getAllArgs(options && isObj(options) ? options : {}, undefined, 'getAllRecords'), index = x.index, store = x.os.store;
        return addRequest(x.os.tx, this, function () { return collectIndex(index.records, a, function (r) { return makeRecord(r.k, r.p, clone(valueOf(store, r.p))); }); });
    }, 0],
    count: [function (query) {
        var x = ix(this);
        indexChecks(x, 'count');
        var range = toRange(query, false, 'count'), index = x.index;
        return addRequest(x.os.tx, this, function () { return countOf(index.records, range); });
    }, 0],
    openCursor: [function (query, direction) { var x = ix(this); return openCursor(this, x.os, query, direction, false, 'openCursor', x); }, 0],
    openKeyCursor: [function (query, direction) { var x = ix(this); return openCursor(this, x.os, query, direction, true, 'openKeyCursor', x); }, 0]
});
function collectIndex(list, a, map) {
    var items = list.filter(function (r) { return inRange(a.range, r.k); });
    if (a.dir === 'prev' || a.dir === 'prevunique') {
        if (a.dir === 'prevunique') {
            /* (each key's first record, highest key first) */
            var firsts = [];
            items.forEach(function (r) { if (!firsts.length || cmp(firsts[firsts.length - 1].k, r.k) !== 0) firsts.push(r); });
            items = firsts.reverse();
        } else items.reverse();
    } else if (a.dir === 'nextunique') {
        var f = [];
        items.forEach(function (r) { if (!f.length || cmp(f[f.length - 1].k, r.k) !== 0) f.push(r); });
        items = f;
    }
    var out = [];
    for (var i = 0; i < items.length && (!a.count || out.length < a.count); i++) out.push(map(items[i]));
    return out;
}
getters(IDBIndex.prototype, {
    objectStore: function () { return ix(this).storeObj; },
    keyPath: function () { var x = ix(this); if (x.kpObj === undefined) x.kpObj = kpValue(x.index.keyPath); return x.kpObj; },
    multiEntry: function () { return ix(this).index.multiEntry; },
    unique: function () { return ix(this).index.unique; }
});
Object.defineProperty(IDBIndex.prototype, 'name', { enumerable: true, configurable: true,
    get: Object.defineProperty(function () { return ix(this).index.name; }, 'name', { value: 'get name' }),
    set: Object.defineProperty(function (v) {
        var x = ix(this);
        v = String(v);
        var t = x.os.tx, index = x.index, store = x.os.store;
        if (t.mode !== 'versionchange') throw DE('InvalidStateError', "Failed to set the 'name' property on 'IDBIndex': The database is not running a version change transaction.");
        if (index.deleted || store.deleted) throw DE('InvalidStateError', "Failed to set the 'name' property on 'IDBIndex': The index has been deleted.");
        checkActive(t, 'name');
        if (index.name === v) return;
        if (store.indexes.has(v)) throw DE('ConstraintError', "Failed to set the 'name' property on 'IDBIndex': An index with the specified name already exists.");
        var old = index.name;
        store.indexes.delete(old); store.indexes.set(v, index); index.name = v;
        t.undo.push(function () { store.indexes.delete(v); store.indexes.set(old, index); index.name = old; });
    }, 'name', { value: 'set name' }) });

/* ================================================================ cursors */
function IDBCursor() { throw TE("Failed to construct 'IDBCursor': Illegal constructor"); }
function IDBCursorWithValue() { throw TE("Failed to construct 'IDBCursorWithValue': Illegal constructor"); }
IDBCursorWithValue.prototype = Object.create(IDBCursor.prototype, { constructor: { value: IDBCursorWithValue, writable: true, configurable: true } });
Object.setPrototypeOf(IDBCursorWithValue, IDBCursor);
function cu(o) { var s = CU.get(o); if (!s) throw TE('Illegal invocation'); return s; }
var DIRS = ['next', 'nextunique', 'prev', 'prevunique'];
function openCursor(source, s, query, direction, keyOnly, what, x) {
    if (x) indexChecks(x, what);
    else storeChecks(s, what, false);
    var range = toRange(query, false, what);
    var dir = direction === undefined ? 'next' : String(direction);
    if (DIRS.indexOf(dir) < 0) throw TE("Failed to execute '" + what + "': The provided value '" + dir + "' is not a valid enum value of type IDBCursorDirection.");
    var c = Object.create(keyOnly ? IDBCursor.prototype : IDBCursorWithValue.prototype);
    var cs = { source: source, store: s.store, index: x ? x.index : null, tx: s.tx, dir: dir, range: range, keyOnly: keyOnly,
               position: null, osPosition: null, key: undefined, pk: undefined, value: undefined, gotValue: false, request: null, keyObj: undefined, pkObj: undefined };
    CU.set(c, cs);
    var r = addRequest(s.tx, source, function () { return iterate(cs, c, null, null, 1); });
    cs.request = r;
    return r;
}
function iterate(cs, c, key, pk, count) {
    var list = cs.index ? cs.index.records : cs.store.records;
    var isIndex = !!cs.index;
    var fwd = cs.dir === 'next' || cs.dir === 'nextunique', unique = cs.dir === 'nextunique' || cs.dir === 'prevunique';
    var pos = cs.position, ops = cs.osPosition, found = null;
    var recK = function (r) { return r.k; }, recP = function (r) { return isIndex ? r.p : r.k; };
    while (count > 0) {
        found = null;
        if (fwd) {
            for (var i = 0; i < list.length; i++) {
                var r = list[i], k = recK(r);
                if (!inRange(cs.range, k)) continue;
                if (key) {
                    var ck = cmp(k, key);
                    if (ck < 0) continue;
                    if (pk && ck === 0 && cmp(recP(r), pk) < 0) continue;
                }
                if (pos) {
                    var cp = cmp(k, pos);
                    if (unique) { if (cp <= 0) continue; }
                    else if (cp < 0 || (cp === 0 && (!isIndex || cmp(recP(r), ops) <= 0))) continue;
                }
                found = r;
                break;
            }
        } else {
            for (var j = list.length - 1; j >= 0; j--) {
                var q = list[j], qk = recK(q);
                if (!inRange(cs.range, qk)) continue;
                if (key) {
                    var dk = cmp(qk, key);
                    if (dk > 0) continue;
                    if (pk && dk === 0 && cmp(recP(q), pk) > 0) continue;
                }
                if (pos) {
                    var dp = cmp(qk, pos);
                    if (unique) { if (dp >= 0) continue; }
                    else if (dp > 0 || (dp === 0 && (!isIndex || cmp(recP(q), ops) >= 0))) continue;
                }
                found = q;
                if (unique) {
                    /* (the first record of that key) */
                    while (j > 0 && cmp(recK(list[j - 1]), qk) === 0 && inRange(cs.range, recK(list[j - 1]))) found = list[--j];
                }
                break;
            }
        }
        if (!found) {
            cs.key = undefined; cs.pk = undefined; cs.value = undefined; cs.gotValue = false;
            if (!isIndex) cs.position = null;
            return null;
        }
        pos = recK(found);
        ops = recP(found);
        key = null; pk = null;
        count--;
    }
    cs.position = pos;
    cs.osPosition = ops;
    cs.key = pos;
    cs.pk = ops;
    cs.keyObj = undefined; cs.pkObj = undefined;
    if (!cs.keyOnly) cs.value = clone(isIndex ? valueOf(cs.store, found.p) : found.v);
    cs.gotValue = true;
    return c;
}
function cursorChecks(cs, what) {
    if (cs.tx.state !== 'active') throw DE('TransactionInactiveError', "Failed to execute '" + what + "' on 'IDBCursor': The transaction is not active.");
    if (cs.store.deleted || (cs.index && cs.index.deleted)) throw DE('InvalidStateError', "Failed to execute '" + what + "' on 'IDBCursor': The cursor's source or effective object store has been deleted.");
}
function cursorAgain(c, cs, run) {
    cs.gotValue = false;
    var rs = RQ.get(cs.request);
    rs.done = false;
    cs.tx.requests.push(cs.request);
    cs.tx.queue.push({ request: cs.request, run: run });
    schedule(cs.tx);
}
getters(IDBCursor.prototype, {
    source: function () { return cu(this).source; },
    direction: function () { return cu(this).dir; },
    key: function () { var cs = cu(this); if (cs.key === undefined) return undefined; if (cs.keyObj === undefined) cs.keyObj = keyValue(cs.key); return cs.keyObj; },
    primaryKey: function () { var cs = cu(this); if (cs.pk === undefined) return undefined; if (cs.pkObj === undefined) cs.pkObj = keyValue(cs.pk); return cs.pkObj; },
    request: function () { return cu(this).request; }
});
getters(IDBCursorWithValue.prototype, { value: function () { return cu(this).value; } });
methods(IDBCursor.prototype, {
    advance: [function (count) {
        var cs = cu(this);
        need(arguments, 1, 'advance');
        var n = Number(count);
        if (!isFinite(n) || Math.trunc(n) < 0 || Math.trunc(n) > 4294967295) throw TE("Failed to execute 'advance' on 'IDBCursor': Value is outside the 'unsigned long' value range.");
        n = Math.trunc(n);
        if (n === 0) throw TE("Failed to execute 'advance' on 'IDBCursor': A count argument with value 0 (zero) was supplied, must be greater than 0.");
        cursorChecks(cs, 'advance');
        if (!cs.gotValue) throw DE('InvalidStateError', "Failed to execute 'advance' on 'IDBCursor': The cursor is being iterated or has iterated past its end.");
        var c = this;
        cursorAgain(c, cs, function () { return iterate(cs, c, null, null, n); });
    }, 1],
    'continue': [function (key) {
        var cs = cu(this);
        cursorChecks(cs, 'continue');
        if (!cs.gotValue) throw DE('InvalidStateError', "Failed to execute 'continue' on 'IDBCursor': The cursor is being iterated or has iterated past its end.");
        var k = null;
        if (key !== undefined) {
            k = toKey(key);
            if (k === INVALID) throw DE('DataError', "Failed to execute 'continue' on 'IDBCursor': The parameter is not a valid key.");
            var fwd = cs.dir === 'next' || cs.dir === 'nextunique';
            var c0 = cmp(k, cs.position);
            if (fwd ? c0 <= 0 : c0 >= 0) throw DE('DataError', "Failed to execute 'continue' on 'IDBCursor': The parameter is " + (fwd ? 'less than or equal to' : 'greater than or equal to') + ' this cursor\'s position.');
        }
        var c = this;
        cursorAgain(c, cs, function () { return iterate(cs, c, k, null, 1); });
    }, 0],
    continuePrimaryKey: [function (key, primaryKey) {
        var cs = cu(this);
        need(arguments, 2, 'continuePrimaryKey');
        cursorChecks(cs, 'continuePrimaryKey');
        if (!cs.index) throw DE('InvalidAccessError', "Failed to execute 'continuePrimaryKey' on 'IDBCursor': The cursor's source is not an index.");
        if (cs.dir !== 'next' && cs.dir !== 'prev') throw DE('InvalidAccessError', "Failed to execute 'continuePrimaryKey' on 'IDBCursor': The cursor's direction is not 'next' or 'prev'.");
        if (!cs.gotValue) throw DE('InvalidStateError', "Failed to execute 'continuePrimaryKey' on 'IDBCursor': The cursor is being iterated or has iterated past its end.");
        var k = toKey(key);
        if (k === INVALID) throw DE('DataError', "Failed to execute 'continuePrimaryKey' on 'IDBCursor': The parameter is not a valid key.");
        var p = toKey(primaryKey);
        if (p === INVALID) throw DE('DataError', "Failed to execute 'continuePrimaryKey' on 'IDBCursor': The parameter is not a valid key.");
        var c1 = cmp(k, cs.position);
        if (cs.dir === 'next' && (c1 < 0 || (c1 === 0 && cmp(p, cs.osPosition) <= 0))) throw DE('DataError', "Failed to execute 'continuePrimaryKey' on 'IDBCursor': The parameters are less than or equal to this cursor's position.");
        if (cs.dir === 'prev' && (c1 > 0 || (c1 === 0 && cmp(p, cs.osPosition) >= 0))) throw DE('DataError', "Failed to execute 'continuePrimaryKey' on 'IDBCursor': The parameters are greater than or equal to this cursor's position.");
        var c = this;
        cursorAgain(c, cs, function () { return iterate(cs, c, k, p, 1); });
    }, 2],
    update: [function (value) {
        var cs = cu(this);
        need(arguments, 1, 'update');
        cursorChecks(cs, 'update');
        if (cs.tx.mode === 'readonly') throw DE('ReadOnlyError', "Failed to execute 'update' on 'IDBCursor': The record may not be updated inside a read-only transaction.");
        if (!cs.gotValue || cs.keyOnly) throw DE('InvalidStateError', "Failed to execute 'update' on 'IDBCursor': The cursor is being iterated or has iterated past its end, or is a key cursor.");
        var t = cs.tx, was = t.state;
        t.state = 'inactive';
        var cl;
        try { cl = clone(value); } finally { if (t.state === 'inactive') t.state = was; }
        var store = cs.store, pk = cs.pk;
        if (store.keyPath !== null) {
            var kk = evalKeyPath(cl, store.keyPath);
            if (kk === FAIL || kk === INVALID || cmp(kk, pk) !== 0) throw DE('DataError', "Failed to execute 'update' on 'IDBCursor': The effective object store of this cursor uses in-line keys and evaluating the key path of the value parameter results in a different value than the cursor's effective key.");
        }
        return addRequest(t, this, function () { return keyValue(storeRecord(t, store, cl, pk, false)); });
    }, 1],
    'delete': [function () {
        var cs = cu(this);
        cursorChecks(cs, 'delete');
        if (cs.tx.mode === 'readonly') throw DE('ReadOnlyError', "Failed to execute 'delete' on 'IDBCursor': The record may not be deleted inside a read-only transaction.");
        if (!cs.gotValue || cs.keyOnly) throw DE('InvalidStateError', "Failed to execute 'delete' on 'IDBCursor': The cursor is being iterated or has iterated past its end, or is a key cursor.");
        var t = cs.tx, store = cs.store, pk = cs.pk;
        return addRequest(t, this, function () { var i = storeFind(store, pk); if (i >= 0) deleteRecordAt(t, store, i); return undefined; });
    }, 0]
});

/* ================================================================ the factory: open, deleteDatabase */
function IDBFactory() { throw TE("Failed to construct 'IDBFactory': Illegal constructor"); }
function queueFor(name) {
    var o = originDBs();
    var q = o.queues.get(name);
    if (!q) { q = []; o.queues.set(name, q); }
    return q;
}
function runQueue(name) {
    var q = queueFor(name);
    if (!q.length || q[0].running) return;
    q[0].running = true;
    q[0].run(function () { q.shift(); later(function () { runQueue(name); }); });
}
function enqueue(name, run) {
    var q = queueFor(name);
    q.push({ run: run, running: false });
    later(function () { runQueue(name); });
}
/* the other connections told of the version change; when they are all closed, go on */
function waitForOthers(db, except, oldV, newV, request, then) {
    var others = db.connections.filter(function (c) { return c !== except && !c.closed; });
    others.forEach(function (c) {
        if (c.closePending) return;
        fire(c.obj, new IDBVersionChangeEvent('versionchange', { oldVersion: oldV, newVersion: newV }));
    });
    var open = function () { return db.connections.filter(function (c) { return c !== except && !c.closed; }); };
    var blockedFired = false;
    var check = function () {
        if (!open().length) { then(); return; }
        if (!blockedFired) {
            blockedFired = true;
            fire(request, new IDBVersionChangeEvent('blocked', { oldVersion: oldV, newVersion: newV }));
            if (!open().length) { then(); return; }
        }
        global.setTimeout(check, 5);
    };
    later(check);
}
function requestDone(request, result, error) {
    var rs = RQ.get(request);
    rs.done = true;
    rs.result = result;
    rs.error = error;
}
methods(IDBFactory.prototype, {
    open: [function (name, version) {
        if (!FAC.has(this)) throw TE('Illegal invocation');
        need(arguments, 1, 'open');
        name = String(name);
        if (version !== undefined) {
            var v = Number(version);
            if (!isFinite(v)) throw TE("Failed to execute 'open' on 'IDBFactory': Value is not of type 'unsigned long long'.");
            v = Math.trunc(v);
            if (v < 0 || v > 9007199254740991) throw TE("Failed to execute 'open' on 'IDBFactory': Value is outside the 'unsigned long long' value range.");
            if (v === 0) throw TE("Failed to execute 'open' on 'IDBFactory': The version provided must not be 0.");
            version = v;
        }
        var request = newRequest(null, null, true);
        enqueue(name, function (done) {
            var o = originDBs();
            var db = o.dbs.get(name);
            if (db && db.removed) { o.dbs.delete(name); db = null; }
            var ver = version === undefined ? (db ? db.version : 1) : version;
            if (db && db.version > ver) {
                requestDone(request, undefined, DE('VersionError', 'The requested version (' + ver + ') is less than the existing version (' + db.version + ').'));
                fire(request, new Ev('error', { bubbles: true, cancelable: true }));
                done();
                return;
            }
            var created = false;
            if (!db) { db = { name: name, version: 0, stores: new Map(), connections: [], removed: false }; o.dbs.set(name, db); created = true; }
            var conn = newConnection(db);
            if (db.version >= ver) {
                requestDone(request, conn.obj, null);
                fire(request, new Ev('success', { bubbles: false, cancelable: false }));
                done();
                return;
            }
            waitForOthers(db, conn, db.version, ver, request, function () {
                if (conn.closePending) {
                    requestDone(request, undefined, DE('AbortError', 'The connection was closed.'));
                    fire(request, new Ev('error', { bubbles: true, cancelable: true }));
                    done();
                    return;
                }
                var oldV = db.version;
                var t = newTransaction(conn, Array.from(db.stores.values()), 'versionchange', 'default');
                t.oldVersion = oldV;
                t.oldStoreNames = conn.storeNames.slice();
                t.dbCreated = created;
                t.started = true;
                conn.upgrade = t;
                db.version = ver;
                conn.version = ver;
                var rs = RQ.get(request);
                rs.tx = t;
                requestDone(request, conn.obj, null);
                t.onDone = function (aborted) {
                    rs.tx = null;
                    if (aborted || conn.closePending) {
                        if (!aborted) { db.version = oldV; }
                        if (created && aborted) db.removed = true;
                        requestDone(request, undefined, DE('AbortError', aborted ? 'The upgrade transaction was aborted.' : 'The connection was closed.'));
                        if (!aborted) conn.version = oldV;
                        later(function () { fire(request, new Ev('error', { bubbles: true, cancelable: true })); done(); });
                    } else {
                        later(function () { fire(request, new Ev('success', { bubbles: false, cancelable: false })); done(); });
                    }
                };
                var ev = new IDBVersionChangeEvent('upgradeneeded', { oldVersion: oldV, newVersion: ver });
                t.state = 'active';
                var threw = fire(request, ev);
                if (t.state === 'active') t.state = 'inactive';
                if (threw) abortTx(t, DE('AbortError', 'An upgradeneeded handler threw.'));
                else schedule(t);
            });
        });
        return request;
    }, 1],
    deleteDatabase: [function (name) {
        if (!FAC.has(this)) throw TE('Illegal invocation');
        need(arguments, 1, 'deleteDatabase');
        name = String(name);
        var request = newRequest(null, null, true);
        enqueue(name, function (done) {
            var o = originDBs();
            var db = o.dbs.get(name);
            if (db && db.removed) { o.dbs.delete(name); db = null; }
            var finish = function (oldV) {
                if (db) o.dbs.delete(name);
                requestDone(request, undefined, null);
                fire(request, new IDBVersionChangeEvent('success', { oldVersion: oldV, newVersion: null }));
                done();
            };
            if (!db) { finish(0); return; }
            waitForOthers(db, null, db.version, null, request, function () { finish(db.version); });
        });
        return request;
    }, 1],
    databases: [function () {
        if (!FAC.has(this)) return Promise.reject(TE('Illegal invocation'));
        var o = originDBs(), out = [];
        o.dbs.forEach(function (db, n) { if (!db.removed && db.version > 0) out.push({ name: n, version: db.version }); });
        return Promise.resolve(out);
    }, 0],
    cmp: [function (a, b) {
        if (!FAC.has(this)) throw TE('Illegal invocation');
        need(arguments, 2, 'cmp');
        return cmp(needKey(a, 'cmp'), needKey(b, 'cmp'));
    }, 2]
});
var FAC = new WeakSet();

/* ---- install ---- */
function iface(name, C, len) {
    Object.defineProperty(C, 'name', { value: name, configurable: true });
    Object.defineProperty(C, 'length', { value: len || 0, configurable: true });
    Object.defineProperty(C, 'prototype', { writable: false, enumerable: false, configurable: false });
    Object.defineProperty(C.prototype, 'constructor', { value: C, writable: true, enumerable: false, configurable: true });
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
    Object.defineProperty(global, name, { value: C, writable: true, enumerable: false, configurable: true });
}
iface('IDBKeyRange', IDBKeyRange);
iface('IDBRequest', IDBRequest);
iface('IDBOpenDBRequest', IDBOpenDBRequest);
iface('IDBDatabase', IDBDatabase);
iface('IDBTransaction', IDBTransaction);
iface('IDBObjectStore', IDBObjectStore);
iface('IDBIndex', IDBIndex);
iface('IDBCursor', IDBCursor);
iface('IDBCursorWithValue', IDBCursorWithValue);
iface('IDBFactory', IDBFactory);
iface('IDBVersionChangeEvent', IDBVersionChangeEvent, 1);
iface('IDBRecord', IDBRecord);
var factory = Object.create(IDBFactory.prototype);
FAC.add(factory);
Object.defineProperty(global, 'indexedDB', { configurable: true, enumerable: true, get: Object.defineProperty(function () { return factory; }, 'name', { value: 'get indexedDB' }) });
})
