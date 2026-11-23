/*
 * storage_buckets.js - the Storage Buckets API (WICG): navigator.storageBuckets (StorageBucketManager) and
 * StorageBucket.  A bucket is a record of its origin's, shared by the realms of this heap (__cyberShared.buckets), so a
 * window and its workers see one set; its indexedDB, caches and getDirectory() are the origin's own stores under names
 * that are the bucket's (a prefix), and a deleted bucket's handles reject with UnknownError.  Secure contexts only.
 * Installed by platform_api_install (fn(global, window)).
 */
(function (global, win) {
'use strict';
var Nav = win ? global.Navigator : global.WorkerNavigator;
if (!Nav || !Nav.prototype || typeof global.StorageBucketManager === 'function') return;
var P = Promise;
function TE(m) { return new TypeError(m); }
function DE(name, m) { return new global.DOMException(m, name); }
function isObj(x) { return x !== null && (typeof x === 'object' || typeof x === 'function'); }
function iface(name, C) {
    Object.defineProperty(C, 'name', { value: name, configurable: true });
    Object.defineProperty(C.prototype, 'constructor', { value: C, writable: true, configurable: true });
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
    Object.defineProperty(C, 'prototype', { writable: false, enumerable: false, configurable: false });
    Object.defineProperty(global, name, { value: C, writable: true, configurable: true });
    if (global.__cyberSecureOnly) global.__cyberSecureOnly.push(name);
}
function illegal(name) { return function () { throw TE("Failed to construct '" + name + "': Illegal constructor"); }; }
function method(o, k, len, f) {
    Object.defineProperty(f, 'name', { value: k });
    Object.defineProperty(f, 'length', { value: len });
    Object.defineProperty(o, k, { value: f, writable: true, enumerable: true, configurable: true });
}
var S = new WeakMap();
function st(o) { var s = S.get(o); if (!s) throw TE('Illegal invocation'); return s; }

/* ---- the origin's buckets ---- */
var SH = global.__cyberShared && typeof global.__cyberShared === 'object' ? global.__cyberShared : {};
var origin = function () { try { return String(global.location.origin); } catch (e) { return 'null'; } };
var store = function () {
    var all = SH.buckets || (SH.buckets = { seq: 0, by: {} });
    var o = origin();
    return all.by[o] || (all.by[o] = {});
};
var validName = function (n) { return n.length > 0 && n.length <= 64 && /^[a-z0-9][a-z0-9_-]*$/.test(n); };
var nameArg = function (v, m) {
    var n = String(v);
    if (!validName(n)) throw TE("Failed to execute '" + m + "' on 'StorageBucketManager': The bucket name '" + n + "' is not a valid name.");
    return n;
};
var prefixOf = function (rec) { return '__cyber_bucket_' + rec.id + '_'; };
var live = function (rec) { var r = store()[rec.name]; return r && r.id === rec.id; };
var gone = function () { return P.reject(DE('UnknownError', 'The bucket has been deleted.')); };
/* (an opaque origin's document has no storage) */
var usable = function () { return origin() !== 'null'; };

/* ================================================================ StorageBucketManager */
var StorageBucketManager = illegal('StorageBucketManager');
iface('StorageBucketManager', StorageBucketManager);
var MP = StorageBucketManager.prototype;
var mgr = null;
method(MP, 'open', 1, function open(name, options) {
    try {
        st(this);
        if (arguments.length < 1) throw TE("Failed to execute 'open' on 'StorageBucketManager': 1 argument required, but only 0 present.");
        var n = nameArg(name, 'open');
        var o = options === undefined || options === null ? {} : options;
        if (!isObj(o)) throw TE("Failed to execute 'open' on 'StorageBucketManager': The provided value is not of type 'StorageBucketOptions'.");
        var du = o.durability === undefined ? 'relaxed' : String(o.durability);
        if (du !== 'strict' && du !== 'relaxed') throw TE("Failed to read the 'durability' property: The provided value '" + du + "' is not a valid enum value of type StorageBucketDurability.");
        var q = o.quota;
        if (q !== undefined) { q = Number(q); if (!isFinite(q) || q < 0) throw TE("Failed to read the 'quota' property: The value is not a valid unsigned long long."); if (q === 0) throw TE("Failed to execute 'open': The bucket's quota must be greater than zero."); }
        var ex = o.expires === undefined ? null : Number(o.expires);
        if (ex !== null && !isFinite(ex)) throw TE("Failed to read the 'expires' property: The provided double value is non-finite.");
        if (!usable()) throw DE('SecurityError', 'Access to storage is denied for an opaque origin.');
        var b = store(), rec = b[n];
        if (!rec) {
            var all = SH.buckets;
            rec = b[n] = { id: ++all.seq, name: n, durability: du, persisted: !!o.persisted, expires: ex, quota: q === undefined ? null : q };
        }
        return P.resolve(bucketObj(rec));
    } catch (e) { return P.reject(e); }
});
method(MP, 'keys', 0, function keys() {
    try { st(this); if (!usable()) throw DE('SecurityError', 'Access to storage is denied for an opaque origin.'); return P.resolve(Object.keys(store()).sort()); }
    catch (e) { return P.reject(e); }
});
method(MP, 'delete', 1, function (name) {
    try {
        st(this);
        if (arguments.length < 1) throw TE("Failed to execute 'delete' on 'StorageBucketManager': 1 argument required, but only 0 present.");
        var n = nameArg(name, 'delete');
        if (!usable()) throw DE('SecurityError', 'Access to storage is denied for an opaque origin.');
        var b = store(), rec = b[n];
        if (!rec) return P.resolve(undefined);
        delete b[n];
        return clearStores(rec).then(function () { return undefined; }, function () { return undefined; });
    } catch (e) { return P.reject(e); }
});
Object.defineProperty(MP.delete, 'name', { value: 'delete' });
var managerObj = function () {
    if (mgr) return mgr;
    mgr = Object.create(MP);
    S.set(mgr, {});
    return mgr;
};
var gsb = { storageBuckets: function () { if (!(this instanceof Nav)) throw TE('Illegal invocation'); return managerObj(); } }.storageBuckets;
Object.defineProperty(gsb, 'name', { value: 'get storageBuckets' });
Object.defineProperty(Nav.prototype, 'storageBuckets', { get: gsb, enumerable: true, configurable: true });
if (global.__cyberSecureOnly) global.__cyberSecureOnly.push([Nav.prototype, 'storageBuckets']);

/* ---- a bucket's stores: the origin's, under its names ---- */
var idbView = function (rec) {
    var f = global.indexedDB, IF = global.IDBFactory;
    if (!f || !IF) return null;
    var pre = prefixOf(rec), v = Object.create(IF.prototype);
    method(v, 'open', 1, function open(name, version) { return arguments.length > 1 ? f.open(pre + String(name), version) : f.open(pre + String(name)); });
    method(v, 'deleteDatabase', 1, function deleteDatabase(name) { return f.deleteDatabase(pre + String(name)); });
    method(v, 'cmp', 2, function cmp(a, b) { return f.cmp(a, b); });
    method(v, 'databases', 0, function databases() {
        return f.databases().then(function (l) {
            return l.filter(function (d) { return d.name.indexOf(pre) === 0; }).map(function (d) { return { name: d.name.slice(pre.length), version: d.version }; });
        });
    });
    return v;
};
var cachesView = function (rec) {
    var c = global.caches, CS = global.CacheStorage;
    if (!c || !CS) return null;
    var pre = prefixOf(rec), v = Object.create(CS.prototype);
    method(v, 'open', 1, function open(name) { return c.open(pre + String(name)); });
    method(v, 'has', 1, function has(name) { return c.has(pre + String(name)); });
    method(v, 'delete', 1, function (name) { return c.delete(pre + String(name)); });
    Object.defineProperty(v.delete, 'name', { value: 'delete' });
    method(v, 'keys', 0, function keys() {
        return c.keys(Symbol.for('cyber.bucketKeys')).then(function (l) { return l.filter(function (k) { return k.indexOf(pre) === 0; }).map(function (k) { return k.slice(pre.length); }); });
    });
    method(v, 'match', 1, function match(req, opts) {
        var o = opts || {};
        if (o.cacheName !== undefined) return c.match(req, Object.assign({}, o, { cacheName: pre + String(o.cacheName) }));
        return v.keys().then(function (names) {
            var i = 0;
            var next = function () {
                if (i >= names.length) return undefined;
                return c.open(pre + names[i++]).then(function (cache) { return cache.match(req, o); }).then(function (r) { return r || next(); });
            };
            return next();
        });
    });
    return v;
};
/* (what the bucket holds: its caches' bodies, its databases counted small) */
var usageOf = function (rec) {
    var c = global.caches, pre = prefixOf(rec);
    if (!c) return P.resolve(0);
    return c.keys(Symbol.for('cyber.bucketKeys')).then(function (names) {
        var mine = names.filter(function (k) { return k.indexOf(pre) === 0; }), total = 0;
        return mine.reduce(function (p, nm) {
            return p.then(function () { return c.open(nm); }).then(function (cache) { return cache.keys().then(function (reqs) {
                return reqs.reduce(function (p2, rq) {
                    return p2.then(function () { return cache.match(rq); }).then(function (r) { return r ? r.clone().arrayBuffer() : null; })
                        .then(function (ab) { total += (ab ? ab.byteLength : 0) + String(rq.url).length; });
                }, P.resolve());
            }); });
        }, P.resolve()).then(function () { return total; });
    }, function () { return 0; });
};
var clearStores = function (rec) {
    var pre = prefixOf(rec), jobs = [];
    var c = global.caches;
    if (c) jobs.push(c.keys(Symbol.for('cyber.bucketKeys')).then(function (names) { return P.all(names.filter(function (k) { return k.indexOf(pre) === 0; }).map(function (k) { return c.delete(k); })); }));
    var f = global.indexedDB;
    if (f && typeof f.databases === 'function') jobs.push(f.databases().then(function (l) {
        return P.all(l.filter(function (d) { return d.name.indexOf(pre) === 0; }).map(function (d) {
            return new P(function (res) { var r = f.deleteDatabase(d.name); r.onsuccess = r.onerror = r.onblocked = function () { res(); }; });
        }));
    }));
    return P.all(jobs);
};

/* ================================================================ StorageBucket */
var StorageBucket = illegal('StorageBucket');
iface('StorageBucket', StorageBucket);
var BP = StorageBucket.prototype;
var bucketObj = function (rec) {
    var o = Object.create(BP);
    S.set(o, { rec: rec, idb: undefined, caches: undefined });
    return o;
};
var getter = function (k, f) {
    var g = { [k]: function () { return f(st(this)); } }[k];
    Object.defineProperty(g, 'name', { value: 'get ' + k });
    Object.defineProperty(BP, k, { get: g, enumerable: true, configurable: true });
};
var op = function (k, len, f) {
    method(BP, k, len, function () {
        var s;
        try { s = st(this); } catch (e) { return P.reject(e); }
        if (!live(s.rec)) return gone();
        try { return P.resolve(f.apply(s, [s.rec].concat(Array.prototype.slice.call(arguments)))); } catch (e) { return P.reject(e); }
    });
    Object.defineProperty(BP[k], 'name', { value: k });
};
getter('name', function (s) { return s.rec.name; });
if (win) op('persist', 0, function (rec) { rec.persisted = true; return true; });
op('persisted', 0, function (rec) { return rec.persisted; });
op('estimate', 0, function (rec) {
    return usageOf(rec).then(function (u) { return { quota: rec.quota !== null ? rec.quota : 1073741824, usage: u }; });
});
op('setExpires', 1, function (rec, ex) {
    var v = Number(ex);
    if (!isFinite(v)) throw TE("Failed to execute 'setExpires' on 'StorageBucket': The provided double value is non-finite.");
    rec.expires = v;
    return undefined;
});
op('expires', 0, function (rec) { return rec.expires; });
op('durability', 0, function (rec) { return rec.durability; });
op('getDirectory', 0, function (rec) {
    var sm = global.navigator && global.navigator.storage;
    if (!sm || typeof sm.getDirectory !== 'function') throw DE('NotSupportedError', 'No file system.');
    return sm.getDirectory().then(function (root) { return root.getDirectoryHandle(prefixOf(rec), { create: true }); });
});
getter('indexedDB', function (s) { if (s.idb === undefined) s.idb = idbView(s.rec); return s.idb; });
getter('caches', function (s) { if (s.caches === undefined) s.caches = cachesView(s.rec); return s.caches; });
})(typeof globalThis !== 'undefined' ? globalThis : this, typeof window !== 'undefined' ? window : undefined);
