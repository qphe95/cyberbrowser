/*
 * cache_storage.js - the Cache API (Service Workers, "Cache" and "CacheStorage"): caches.open/has/delete/keys/match,
 * Cache's match/matchAll/add/addAll/put/delete/keys.  The caches are the origin's, shared by the realms of this heap
 * (windows, frames, workers: __cyberShared, platform_api.c), held as plain records (fetch.js __cyberFetch
 * cacheRequest/cacheResponse) so each realm gets its own Request and Response objects back.  Installed by
 * platform_api_install (fn(global, window)) after fetch.js.
 */
(function (global, win) {
'use strict';
if (typeof global.CacheStorage === 'function' || typeof global.Request !== 'function') return;
if (global.__cyberRealmKind && global.__cyberWorkerInsecure) return;
var F = global.__cyberFetch;
if (!F || !F.cacheRequest) return;

function TE(m) { return new TypeError(m); }
function DE(name, m) { return new global.DOMException(m, name); }
function isObj(x) { return x !== null && (typeof x === 'object' || typeof x === 'function'); }
var P = Promise;
function iface(name, C) {
    Object.defineProperty(C, 'name', { value: name, configurable: true });
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
    Object.defineProperty(C, 'prototype', { writable: false, enumerable: false, configurable: false });
    Object.defineProperty(global, name, { value: C, writable: true, configurable: true });
}
function methods(proto, list, brand, iname) {
    Object.keys(list).forEach(function (k) {
        var impl = list[k][0], len = list[k][1];
        var f = { [k]: function () {
            if (!brand(this)) return P.reject(TE("Failed to execute '" + k + "' on '" + iname + "': Illegal invocation"));
            try { return impl.apply(this, arguments); } catch (e) { return P.reject(e); }
        } }[k];
        Object.defineProperty(f, 'length', { value: len });
        Object.defineProperty(proto, k, { value: f, writable: true, enumerable: true, configurable: true });
    });
}

/* ---- the origin's caches: { names: [..], map: { name: { entries: [{ req, res }] } } } ---- */
function origin() { try { return String((global.__cyberOriginGet ? global.__cyberOriginGet() : global.location.origin)); } catch (e) { return 'null'; } }
function store() {
    var sh = global.__cyberShared || (global.__cyberCacheLocal || (global.__cyberCacheLocal = {}));
    var all = sh.cacheStorage || (sh.cacheStorage = {});
    var o = origin();
    return all[o] || (all[o] = { names: [], map: Object.create(null) });
}

/* ---- matching (Service Workers "query cache" / "request matches cached item") ---- */
function stripURL(u, ignoreSearch) {
    var x = new global.URL(u);
    x.hash = '';
    if (ignoreSearch) x.search = '';
    return x.href;
}
function header(list, name) {
    var n = name.toLowerCase(), v = null;
    list.forEach(function (h) { if (h[0].toLowerCase() === n) v = v === null ? h[1] : v + ', ' + h[1]; });
    return v;
}
function varyFields(res) {
    var v = header(res.headerList, 'vary');
    return v === null ? [] : v.split(',').map(function (s) { return s.trim(); }).filter(Boolean);
}
function itemMatches(q, item, opts) {
    var qr = q, sr = item.req;
    if (!opts.ignoreMethod && qr.method !== 'GET') return false;
    var a = stripURL(qr.urlList[qr.urlList.length - 1], opts.ignoreSearch), b = stripURL(sr.urlList[sr.urlList.length - 1], opts.ignoreSearch);
    if (a !== b) return false;
    if (!item.res || opts.ignoreVary) return true;
    var fields = varyFields(item.res);
    for (var i = 0; i < fields.length; i++) {
        if (fields[i] === '*') return false;
        if (header(sr.headerList, fields[i]) !== header(qr.headerList, fields[i])) return false;
    }
    return true;
}
function queryCache(data, q, opts) {
    var out = [];
    data.entries.forEach(function (it) { if (!q || itemMatches(q, it, opts)) out.push(it); });
    return out;
}
function options(o, multi) {
    if (o === undefined || o === null) return { ignoreSearch: false, ignoreMethod: false, ignoreVary: false };
    if (!isObj(o)) throw TE("The provided value is not of type 'CacheQueryOptions'.");
    var r = { ignoreSearch: !!o.ignoreSearch, ignoreMethod: !!o.ignoreMethod, ignoreVary: !!o.ignoreVary };
    if (multi) { var cn = o.cacheName; r.cacheName = cn === undefined ? undefined : String(cn); }
    return r;
}
/* (a RequestInfo as a Request of this realm) */
function toRequest(r) { return r instanceof global.Request ? r : new global.Request(r); }
function httpURL(u) { return /^https?:/i.test(u); }

/* ---- Cache ---- */
var DATA = new WeakMap();
function Cache() { throw TE("Failed to construct 'Cache': Illegal constructor"); }
function newCache(data) { var c = Object.create(Cache.prototype); DATA.set(c, data); return c; }
function cacheData(c) { return DATA.get(c); }
function responsesOf(items) { return items.map(function (it) { return F.makeResponse(it.res); }); }
function matchAll(data, request, o) {
    var opts = options(o);
    var q = null;
    if (request !== undefined) {
        var r = toRequest(request);
        q = F.cacheRequest(r);
        if (q.method !== 'GET' && !opts.ignoreMethod) return P.resolve([]);
    }
    return P.resolve(responsesOf(queryCache(data, q, opts)));
}
/* (a response that may go in: not partial, no Vary: *, its body unread) */
function checkResponse(res, what) {
    var st = F.responseState(res);
    if (st.status === 206) throw TE("Failed to execute '" + what + "' on 'Cache': Partial response (status code 206) is unsupported");
    if (varyFields(st).indexOf('*') >= 0) throw TE("Failed to execute '" + what + "' on 'Cache': Vary header contains *");
    return st;
}
function putItems(data, items) {
    items.forEach(function (it) {
        var olds = queryCache(data, it.req, { ignoreSearch: false, ignoreMethod: false, ignoreVary: false });
        data.entries = data.entries.filter(function (e) { return olds.indexOf(e) < 0; });
        data.entries.push(it);
    });
}
methods(Cache.prototype, {
    match: [function (request, o) {
        if (arguments.length < 1) throw TE("Failed to execute 'match' on 'Cache': 1 argument required, but only 0 present.");
        return matchAll(cacheData(this), request, o).then(function (l) { return l.length ? l[0] : undefined; });
    }, 1],
    matchAll: [function (request, o) { return matchAll(cacheData(this), request, o); }, 0],
    add: [function (request) {
        if (arguments.length < 1) throw TE("Failed to execute 'add' on 'Cache': 1 argument required, but only 0 present.");
        return this.addAll([request]).then(function () { });
    }, 1],
    addAll: [function (requests) {
        if (arguments.length < 1) throw TE("Failed to execute 'addAll' on 'Cache': 1 argument required, but only 0 present.");
        if (!isObj(requests) || typeof requests[Symbol.iterator] !== 'function') throw TE("Failed to execute 'addAll' on 'Cache': The provided value cannot be converted to a sequence.");
        var data = cacheData(this);
        var reqs = Array.from(requests, toRequest);
        reqs.forEach(function (r) {
            if (!httpURL(r.url)) throw TE("Failed to execute 'addAll' on 'Cache': Request scheme '" + new global.URL(r.url).protocol.slice(0, -1) + "' is unsupported");
            if (r.method !== 'GET') throw TE("Failed to execute 'addAll' on 'Cache': Request method '" + r.method + "' is unsupported");
        });
        /* (the same request twice: an error, Service Workers addAll step) */
        var recs = reqs.map(function (r) { return F.cacheRequest(r); });
        var fetches = reqs.map(function (r) { return global.fetch(r.clone()); });
        return P.all(fetches).then(function (resps) {
            var reads = resps.map(function (res, k) {
                if (!res.ok) throw TE("Failed to execute 'addAll' on 'Cache': Request failed (" + reqs[k].url + ', status ' + res.status + ')');
                checkResponse(res, 'addAll');
                return F.cacheResponse(res);
            });
            return P.all(reads);
        }).then(function (rrecs) {
            var items = rrecs.map(function (res, k) { return { req: recs[k], res: res }; });
            for (var i = 0; i < items.length; i++)
                for (var j = 0; j < i; j++)
                    if (itemMatches(items[i].req, items[j], { ignoreSearch: false, ignoreMethod: false, ignoreVary: false }))
                        throw DE('InvalidStateError', "Failed to execute 'addAll' on 'Cache': duplicate requests (" + reqs[i].url + ')');
            putItems(data, items);
        });
    }, 1],
    put: [function (request, response) {
        if (arguments.length < 2) throw TE("Failed to execute 'put' on 'Cache': 2 arguments required, but only " + arguments.length + ' present.');
        var data = cacheData(this);
        var r = toRequest(request);
        if (!(response instanceof global.Response) && Object.prototype.toString.call(response) !== '[object Response]') throw TE("Failed to execute 'put' on 'Cache': parameter 2 is not of type 'Response'.");
        if (!httpURL(r.url)) throw TE("Failed to execute 'put' on 'Cache': Request scheme '" + new global.URL(r.url).protocol.slice(0, -1) + "' is unsupported");
        if (r.method !== 'GET') throw TE("Failed to execute 'put' on 'Cache': Request method '" + r.method + "' is unsupported");
        if (r.signal && r.signal.aborted) return P.reject(r.signal.reason !== undefined ? r.signal.reason : DE('AbortError', 'The operation was aborted.'));
        checkResponse(response, 'put');
        if (response.bodyUsed || (response.body && response.body.locked)) throw TE("Failed to execute 'put' on 'Cache': Response body is already used");
        var rec = F.cacheRequest(r);
        return F.cacheResponse(response).then(function (res) { putItems(data, [{ req: rec, res: res }]); });
    }, 2],
    delete: [function (request, o) {
        if (arguments.length < 1) throw TE("Failed to execute 'delete' on 'Cache': 1 argument required, but only 0 present.");
        var data = cacheData(this), opts = options(o);
        var q = F.cacheRequest(toRequest(request));
        if (q.method !== 'GET' && !opts.ignoreMethod) return P.resolve(false);
        var hit = queryCache(data, q, opts);
        data.entries = data.entries.filter(function (e) { return hit.indexOf(e) < 0; });
        return P.resolve(hit.length > 0);
    }, 1],
    keys: [function (request, o) {
        var data = cacheData(this), opts = options(o), q = null;
        if (request !== undefined) {
            q = F.cacheRequest(toRequest(request));
            if (q.method !== 'GET' && !opts.ignoreMethod) return P.resolve([]);
        }
        return P.resolve(queryCache(data, q, opts).map(function (it) { return F.makeRequest(it.req); }));
    }, 0]
}, function (c) { return DATA.has(c); }, 'Cache');
iface('Cache', Cache);

/* ---- CacheStorage ---- */
var CS = new WeakSet();
function CacheStorage() { throw TE("Failed to construct 'CacheStorage': Illegal constructor"); }
methods(CacheStorage.prototype, {
    match: [function (request, o) {
        if (arguments.length < 1) throw TE("Failed to execute 'match' on 'CacheStorage': 1 argument required, but only 0 present.");
        var opts = options(o, true), s = store();
        if (opts.cacheName !== undefined) {
            var d = s.map[opts.cacheName];
            return d ? newCache(d).match(request, o) : P.resolve(undefined);
        }
        var names = s.names.slice(), i = 0;
        var next = function () {
            if (i >= names.length) return undefined;
            var d2 = s.map[names[i++]];
            if (!d2) return next();
            return newCache(d2).match(request, o).then(function (r) { return r !== undefined ? r : next(); });
        };
        return P.resolve().then(next);
    }, 1],
    has: [function (name) {
        if (arguments.length < 1) throw TE("Failed to execute 'has' on 'CacheStorage': 1 argument required, but only 0 present.");
        return P.resolve(!!store().map[String(name)]);
    }, 1],
    open: [function (name) {
        if (arguments.length < 1) throw TE("Failed to execute 'open' on 'CacheStorage': 1 argument required, but only 0 present.");
        var n = String(name), s = store();
        if (!s.map[n]) { s.map[n] = { entries: [] }; s.names.push(n); }
        return P.resolve(newCache(s.map[n]));
    }, 1],
    delete: [function (name) {
        if (arguments.length < 1) throw TE("Failed to execute 'delete' on 'CacheStorage': 1 argument required, but only 0 present.");
        var n = String(name), s = store();
        if (!s.map[n]) return P.resolve(false);
        delete s.map[n];
        s.names = s.names.filter(function (x) { return x !== n; });
        return P.resolve(true);
    }, 1],
    /* (a storage bucket's caches are its own: storage_buckets.js asks with Symbol.for('cyber.bucketKeys')) */
    keys: [function () { var l = store().names.slice(); return P.resolve(arguments[0] === Symbol.for('cyber.bucketKeys') ? l : l.filter(function (n) { return n.indexOf('__cyber_bucket_') !== 0; })); }, 0]
}, function (c) { return CS.has(c); }, 'CacheStorage');
iface('CacheStorage', CacheStorage);

var caches = Object.create(CacheStorage.prototype);
CS.add(caches);
var get = function () { if (this !== global && this !== undefined && this !== null) throw TE('Illegal invocation'); return caches; };
Object.defineProperty(get, 'name', { value: 'get caches' });
/* (a worker's: WorkerGlobalScope's prototype's attribute, the WindowOrWorkerGlobalScope mixin's) */
var WGS = typeof global.WorkerGlobalScope === 'function' && global instanceof global.WorkerGlobalScope ? global.WorkerGlobalScope.prototype : null;
if (WGS) {
    get = function () { if (this !== undefined && this !== null && !(this instanceof global.WorkerGlobalScope)) throw TE('Illegal invocation'); return caches; };
    Object.defineProperty(get, 'name', { value: 'get caches' });
    Object.defineProperty(WGS, 'caches', { get: get, enumerable: true, configurable: true });
} else Object.defineProperty(global, 'caches', { get: get, enumerable: true, configurable: true });
if (global.__cyberSecureOnly) global.__cyberSecureOnly.push('Cache', 'CacheStorage', 'caches');
})(typeof globalThis !== 'undefined' ? globalThis : this, typeof window !== 'undefined' ? window : undefined);
