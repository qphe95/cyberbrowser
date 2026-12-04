/*
 * sw.js - Service Workers (W3C, https://w3c.github.io/ServiceWorker/): navigator.serviceWorker (ServiceWorkerContainer),
 * ServiceWorkerRegistration, ServiceWorker, and a service worker's own global (ServiceWorkerGlobalScope: clients,
 * registration, skipWaiting, install/activate/fetch/message events).
 *
 * The registrations are the origin's, shared by the realms of this heap (__cyberShared.sw, platform_api.c) as plain
 * records; each realm makes its own objects for them.  A service worker runs in a worker realm of its own kind
 * (worker_api.c, __cyberWorkerStart kind 2: its script fetched here first, run there), which hands back an agent for
 * its events.  Clients (windows) are agents too: the realms tell one another of state changes through them, each in
 * a task of its own.  fetch() in a controlled window asks its controller first (fetch.js __cyberSwFetch).
 * Installed by platform_api_install (fn(global, window)) after fetch.js and cache_storage.js.
 */
(function (global, win) {
'use strict';
if (typeof global.ServiceWorkerContainer === 'function' || typeof global.__cyberShared !== 'object') return;
var KIND = global.__cyberRealmKind | 0;          /* (0 window, 1 dedicated, 2 shared, 3 service worker) */
/* (dedicated and shared workers: the interfaces and navigator.serviceWorker, no client of their own here) */
var SH = global.__cyberShared, F = global.__cyberFetch;
if (!F || !F.cacheRequest) return;
var ET = global.EventTarget;

function TE(m) { return new TypeError(m); }
function DE(name, m) { return new global.DOMException(m, name); }
function isObj(x) { return x !== null && (typeof x === 'object' || typeof x === 'function'); }
var P = Promise;
function iface(name, C, parent) {
    Object.defineProperty(C, 'name', { value: name, configurable: true });
    if (parent) { C.prototype = Object.create(parent.prototype); Object.setPrototypeOf(C, parent); }
    Object.defineProperty(C.prototype, 'constructor', { value: C, writable: true, configurable: true });
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
    Object.defineProperty(global, name, { value: C, writable: true, configurable: true });
}
function getters(proto, list, brand) {
    Object.keys(list).forEach(function (k) {
        var g = { [k]: function () { if (brand && !brand(this)) throw TE('Illegal invocation'); return list[k].call(this); } }[k];
        Object.defineProperty(g, 'name', { value: 'get ' + k });
        Object.defineProperty(proto, k, { get: g, enumerable: true, configurable: true });
    });
}
function method(proto, k, len, f) {
    Object.defineProperty(f, 'name', { value: k });
    Object.defineProperty(f, 'length', { value: len });
    Object.defineProperty(proto, k, { value: f, writable: true, enumerable: true, configurable: true });
}
function handlerAttr(proto, type) {
    var key = Symbol('on' + type);
    var d = { enumerable: true, configurable: true,
        get: function () { if (!proto.isPrototypeOf(this)) throw TE('Illegal invocation'); return this[key] || null; },
        set: function (f) {
            if (!proto.isPrototypeOf(this)) throw TE('Illegal invocation');
            var old = this[key];
            if (old && old.__l) this.removeEventListener(type, old.__l);
            if (typeof f === 'function') {
                var self = this, l = function (e) { var r = f.call(self, e); if (r === false && e.cancelable) e.preventDefault(); };
                Object.defineProperty(f, '__l', { value: l, configurable: true });
                this[key] = f;
                this.addEventListener(type, l);
            } else this[key] = null;
        } };
    /* (Web IDL: the accessors' names) */
    Object.defineProperty(d.get, 'name', { value: 'get on' + type });
    Object.defineProperty(d.set, 'name', { value: 'set on' + type });
    Object.defineProperty(proto, 'on' + type, d);
}
function later(f) { global.setTimeout(f, 0); }
function fire(target, ev) {
    try { if (typeof global.__cyberDispatchTrusted === 'function') global.__cyberDispatchTrusted(target, ev); else target.dispatchEvent(ev); }
    catch (e) { if (global.reportError) global.reportError(e); }
}

/* ---- the shared state ---- */
/* (the state of this page: a new top-level document starts afresh, its predecessor's workers gone with it) */
function pageToken() {
    if (KIND !== 0 || !win) return 0;
    try { return String(win.top.location.href).split("#")[0]; } catch (e) { return 0; }
}
/* (each realm keeps the state it first saw: one left over from an earlier page touches only that page's) */
var bound = null;
function hub() {
    if (bound) return bound;
    var s = SH.sw, t = pageToken();
    if (s && t && s.tok && s.tok !== t) s = null;
    if (!s) s = SH.sw = { tok: t, regs: {}, workers: {}, clients: [], starting: [] };
    else if (t && !s.tok) s.tok = t;
    bound = s;
    return s;
}
function myOrigin() { try { return String((global.__cyberOriginGet ? global.__cyberOriginGet() : global.location.origin)); } catch (e) { return 'null'; } }
function uid() { return SH.swNext = (SH.swNext || 0) + 1; }
/* (the registration map's: an unregistered registration is out of it at once, though its workers may still serve the clients
 * they control) */
function regsOf(o) { var h = hub(), out = []; Object.keys(h.regs).forEach(function (k) { var r = h.regs[k]; if (r && !r.gone && !r.uninstalling && r.origin === o) out.push(r); }); return out; }
/* (the registration whose scope is the longest prefix of url) */
function matchReg(url) {
    var best = null, o;
    try { o = new global.URL(url).origin; } catch (e) { return null; }
    regsOf(o).forEach(function (r) { if (url.indexOf(r.scope) === 0 && (!best || r.scope.length > best.scope.length)) best = r; });
    return best;
}
function workerRec(id) { return id ? hub().workers[id] || null : null; }
function liveClients() {
    var h = hub();
    var n0 = h.clients.length;
    h.clients = h.clients.filter(function (c) { try { return c.alive(); } catch (e) { return false; } });
    /* (clients gone: an unregistered registration none use now cleared, a waiting worker activated; "Try Clear Registration",
     * "Try Activate") */
    if (h.clients.length < n0 && !h.sweeping) {
        h.sweeping = true;
        later(function () {
            h.sweeping = false;
            Object.keys(h.regs).forEach(function (k) {
                var r = h.regs[k];
                if (!r || r.gone) return;
                var act = workerRec(r.active);
                var used = act && controlledBy(act.id).length;
                if (r.uninstalling && !used) clearRegistration(r);
                else if (!r.uninstalling && r.waiting && !used) tryActivate(r);
            });
        });
    }
    return h.clients;
}
/* (every realm's: its objects of these records told of a change, in a task) */
function broadcast(kind, a, b) {
    liveClients().forEach(function (c) { try { c.notify(kind, a, b); } catch (e) { } });
    var h = hub();
    Object.keys(h.workers).forEach(function (k) { var w = h.workers[k]; if (w && w.agent) { try { w.agent.notify(kind, a, b); } catch (e) { } } });
}
function setState(w, state) {
    if (w.state === state) return;
    w.state = state;
    broadcast('state', w.id, state);
}
function setRegSlot(r, slot, wid) {
    r[slot] = wid;
    broadcast('reg', r.id);
}
function makeRedundant(w) {
    if (!w || w.state === 'redundant') return;
    var r = hub().regs[w.regId];
    if (r) ['installing', 'waiting', 'active'].forEach(function (s) { if (r[s] === w.id) setRegSlot(r, s, null); });
    setState(w, 'redundant');
    if (w.agent) { try { w.agent.terminate(); } catch (e) { } }
}
function controlledBy(wid) { return liveClients().filter(function (c) { return c.controller === wid; }); }

/* ---- lifecycle (Service Workers "Register", "Update", "Install", "Activate") ---- */
var JS_MIME = /^(text|application)\/(x-)?(java|ecma)script$|^text\/(javascript1\.[0-5]|jscript|livescript)$/i;
function dirOf(path) { return path.slice(0, path.lastIndexOf('/') + 1); }
/* (the script fetched: TypeError for a network error or bad status, SecurityError for a MIME type or scope it does not allow) */
function fetchScript(scriptURL, scopeURL, opts, imported) {
    var init = { headers: { 'Service-Worker': 'script' }, credentials: opts.type === 'module' ? 'omit' : 'same-origin', redirect: 'error',
                 cache: opts.updateViaCache === 'none' || (opts.updateViaCache === 'imports' && !imported) ? 'no-cache' : 'default' };
    init[Symbol.for('cyber.destination')] = 'serviceworker';
    return global.fetch(scriptURL, init).then(function (res) {
        if (!res.ok) throw TE("Failed to register a ServiceWorker for scope ('" + scopeURL + "') with script ('" + scriptURL + "'): A bad HTTP response code (" + res.status + ') was received when fetching the script.');
        var ct = (res.headers.get('content-type') || '').split(';')[0].trim();
        if (!JS_MIME.test(ct)) throw DE('SecurityError', "Failed to register a ServiceWorker for scope ('" + scopeURL + "') with script ('" + scriptURL + "'): The script has an unsupported MIME type ('" + ct + "').");
        var su = new global.URL(scriptURL), sc = new global.URL(scopeURL);
        var allowed = res.headers.get('service-worker-allowed');
        var maxScope = allowed !== null ? new global.URL(allowed, su).pathname : dirOf(su.pathname);
        if (sc.pathname.indexOf(maxScope) !== 0)
            throw DE('SecurityError', "Failed to register a ServiceWorker for scope ('" + scopeURL + "') with script ('" + scriptURL + "'): The path of the provided scope ('" + sc.pathname + "') is not under the max scope allowed ('" + maxScope + "'). Adjust the scope, move the Service Worker script, or use the Service-Worker-Allowed HTTP header to allow the scope.");
        /* (its Content-Security-Policy headers: the worker's own policy, CSP 4.2.1) */
        var cspE = res.headers.get('content-security-policy'), cspR = res.headers.get('content-security-policy-report-only');
        var org = new global.URL(scriptURL).origin, pl = [];
        [[cspE, 'enforce'], [cspR, 'report']].forEach(function (x) { if (x[0]) String(x[0]).split(',').forEach(function (raw) { if (raw.trim()) pl.push({ raw: raw, disposition: x[1], source: 'header', self: org }); }); });
        SCRIPT_CSP[String(scriptURL)] = pl.length ? JSON.stringify(pl) : undefined;
        return res.text();
    }, function (e) {
        if (e && e.name === 'SecurityError') throw e;
        throw TE("Failed to register a ServiceWorker for scope ('" + scopeURL + "') with script ('" + scriptURL + "'): An unknown error occurred when fetching the script.");
    });
}
var SCRIPT_CSP = {};
/* (a worker started: its realm runs the script; resolves with the worker record once it has run, rejects if it threw) */
function startWorker(w, text) {
    return new P(function (resolve, reject) {
        var h = hub();
        var t = new ET();
        w.onEvaluated = function (ok) {
            w.onEvaluated = null;
            if (ok) resolve(w); else reject(TE('ServiceWorker script evaluation failed'));
        };
        h.starting.push(w.id);
        t.addEventListener('error', function () { if (w.onEvaluated) w.onEvaluated(false); });
        if (w.csp === undefined) w.csp = SCRIPT_CSP[String(w.scriptURL)];
        try { global.__cyberWorkerStart(t, w.scriptURL, 2, text, w.type === 'module', w.csp); }
        catch (e) { reject(TE('ServiceWorker script evaluation failed')); }
    });
}
var jobChain = P.resolve();
function job(f) { var p = jobChain.then(f); jobChain = p.catch(function () { }); return p; }
function sameScript(w, url, type) { return w && w.scriptURL === url && w.type === type; }
function newestOf(r) { return workerRec(r.installing) || workerRec(r.waiting) || workerRec(r.active); }
/* (a page still loading: its registration's job waits for its load event, as a browser's runs on
 * a thread of its own, the worker's script (run on the page's thread here) not in the page's way
 * (YouTube's watch page: ~80 ms of its load)) */
function afterPageLoad() {
    var d = global.document;
    if (!d || typeof d.readyState !== 'string' || d.readyState === 'complete' || typeof global.addEventListener !== 'function') return P.resolve();
    return new P(function (res) { global.addEventListener('load', function () { global.setTimeout(res, 0); }, { once: true }); });
}
function register(scriptURL, scopeURL, opts) {
    return afterPageLoad().then(function () { return registerNow(scriptURL, scopeURL, opts); });
}
function registerNow(scriptURL, scopeURL, opts) {
    return job(function () {
        var h = hub(), r = null;
        regsOf(myOrigin()).forEach(function (x) { if (x.scope === scopeURL) r = x; });
        var newest = r ? newestOf(r) : null;
        if (r && sameScript(newest, scriptURL, opts.type)) {
            if (r.updateViaCache !== opts.updateViaCache) { r.updateViaCache = opts.updateViaCache; broadcast('reg', r.id); }
            return r.id;
        }
        if (!r) {
            r = { id: uid(), origin: myOrigin(), scope: scopeURL, updateViaCache: opts.updateViaCache, installing: null, waiting: null, active: null, gone: false };
            h.regs[r.id] = r;
            r.fresh = true;
        } else r.updateViaCache = opts.updateViaCache;
        return update(r, scriptURL, opts.type, true);
    });
}
/* (Update: the script fetched; unchanged, nothing; else a new worker installed) */
function update(r, scriptURL, type, fromRegister) {
    var h = hub();
    var dropFresh = function (e) {
        if (r.fresh && !r.installing && !r.waiting && !r.active) { r.gone = true; delete h.regs[r.id]; }
        throw e;
    };
    return fetchScript(scriptURL, r.scope, { type: type, updateViaCache: r.updateViaCache }).then(function (text) {
        var newest = newestOf(r);
        if (newest && newest.scriptURL === scriptURL && newest.text === text && newest.type === type) return r.id;
        var w = { id: uid(), regId: r.id, scriptURL: scriptURL, type: type, text: text, state: 'parsed', agent: null, skip: false };
        h.workers[w.id] = w;
        return startWorker(w, text).then(function () {
            r.fresh = false;
            return install(r, w);
        }, function (e) { delete h.workers[w.id]; return dropFresh(e); });
    }, dropFresh);
}
function install(r, w) {
    if (r.installing && r.installing !== w.id) makeRedundant(workerRec(r.installing));
    setRegSlot(r, 'installing', w.id);
    setState(w, 'installing');
    broadcast('updatefound', r.id);
    /* (the job's promise: resolved now, its registration's installing worker in place) */
    var done = P.resolve(r.id);
    /* (after the job promise's task: the registration seen with its installing worker first) */
    later(function () { later(function () {
        P.resolve().then(function () { return w.agent ? w.agent.lifecycle('install') : true; }).then(function (ok) {
            if (!ok || w.state === 'redundant') {
                if (r.installing === w.id) setRegSlot(r, 'installing', null);
                setState(w, 'redundant');
                if (!r.installing && !r.waiting && !r.active) { r.gone = true; delete hub().regs[r.id]; }
                return;
            }
            if (r.waiting && r.waiting !== w.id) makeRedundant(workerRec(r.waiting));
            r.installing = null;
            r.waiting = w.id;
            broadcast('reg', r.id);
            setState(w, 'installed');
            tryActivate(r);
        });
    }); });
    return done;
}
function tryActivate(r) {
    var w = workerRec(r.waiting);
    if (!w) return;
    var act = workerRec(r.active);
    if (act && !w.skip && controlledBy(act.id).length) return;
    activate(r);
}
function activate(r) {
    var w = workerRec(r.waiting);
    if (!w) return;
    var old = workerRec(r.active);
    if (old) makeRedundant(old);
    r.waiting = null;
    r.active = w.id;
    broadcast('reg', r.id);
    setState(w, 'activating');
    /* (the clients the old one controlled: this one's now) */
    if (old) liveClients().forEach(function (c) { if (c.controller === old.id) { c.controller = w.id; try { c.notify('controller', w.id); } catch (e) { } } });
    later(function () {
        P.resolve().then(function () { return w.agent ? w.agent.lifecycle('activate') : true; }).then(function () {
            if (w.state === 'activating') setState(w, 'activated');
            broadcast('ready', r.id);
        });
    });
}
function unregister(r) {
    return job(function () {
        if (r.gone) return false;
        r.uninstalling = true;
        var act = workerRec(r.active);
        if (act && controlledBy(act.id).length) return true;
        clearRegistration(r);
        return true;
    });
}
function clearRegistration(r) {
    r.gone = true;
    delete hub().regs[r.id];
    [r.installing, r.waiting, r.active].forEach(function (id) { var w = workerRec(id); if (w) makeRedundant(w); });
}

/* ================================================================ objects of the records, this realm's */
var SWO = new Map(), REGO = new Map();   /* (worker id -> ServiceWorker, registration id -> ServiceWorkerRegistration) */
var SW_ID = new WeakMap(), REG_ID = new WeakMap();
function ServiceWorker() { throw TE("Failed to construct 'ServiceWorker': Illegal constructor"); }
iface('ServiceWorker', ServiceWorker, ET);
getters(ServiceWorker.prototype, {
    scriptURL: function () { return workerRec(SW_ID.get(this).id).scriptURL; },
    state: function () { return SW_ID.get(this).state; }
}, function (o) { return SW_ID.has(o); });
handlerAttr(ServiceWorker.prototype, 'statechange');
handlerAttr(ServiceWorker.prototype, 'error');
method(ServiceWorker.prototype, 'postMessage', 1, function (message, transfer) {
    if (!SW_ID.has(this)) throw TE('Illegal invocation');
    if (arguments.length < 1) throw TE("Failed to execute 'postMessage' on 'ServiceWorker': 1 argument required, but only 0 present.");
    var d = SW_ID.get(this), w = workerRec(d.id);
    if (!w || w.state === 'redundant') return;
    var ports = Array.isArray(transfer) ? transfer : transfer && isObj(transfer) && Array.isArray(transfer.transfer) ? transfer.transfer : [];
    var data = typeof global.structuredClone === 'function' ? global.structuredClone(message, { transfer: ports }) : message;
    var src = sourceForMessage();
    later(function () { if (w.agent) { try { w.agent.message(data, src, ports); } catch (e) { } } });
});
function swObject(id) {
    if (!id) return null;
    var o = SWO.get(id);
    if (!o) {
        var w = workerRec(id);
        if (!w) return null;
        o = Reflect.construct(ET, [], ServiceWorker);
        SW_ID.set(o, { id: id, state: w.state });
        SWO.set(id, o);
    }
    return o;
}
function ServiceWorkerRegistration() { throw TE("Failed to construct 'ServiceWorkerRegistration': Illegal constructor"); }
iface('ServiceWorkerRegistration', ServiceWorkerRegistration, ET);
var isReg = function (o) { return REG_ID.has(o); };
getters(ServiceWorkerRegistration.prototype, {
    installing: function () { return REG_ID.get(this).installing; },
    waiting: function () { return REG_ID.get(this).waiting; },
    active: function () { return REG_ID.get(this).active; },
    scope: function () { return REG_ID.get(this).scope; },
    updateViaCache: function () { var r = hub().regs[REG_ID.get(this).id]; return r ? r.updateViaCache : REG_ID.get(this).uvc; },
    navigationPreload: function () { var d = REG_ID.get(this); return d.np || (d.np = navPreload(d.id)); },
    /* (Background Fetch's manager, idl_apis2_impl.js: keyed by the registration's scope) */
    backgroundFetch: function () {
        var d = REG_ID.get(this);
        if (d.bgf) return d.bgf;
        try { void global.BackgroundFetchManager; } catch (e) { }
        return (d.bgf = typeof global.__cyberBgFetchManager === 'function' ? global.__cyberBgFetchManager(d.scope) : null);
    }
}, isReg);
/* (Background Fetch, the registration's side: whether it has an active worker, and its fetch run there) */
Object.defineProperty(global, '__cyberSwBgFetch', { configurable: true, value: {
    regFor: function (scope) { var h = hub(); for (var id in h.regs) { var r = h.regs[id]; if (r && r.scope === scope && !r.gone) return r; } return null; },
    active: function (scope) { var r = this.regFor(scope); return !!(r && r.active); },
    run: function (scope, rec, kind) {
        var r = this.regFor(scope), w = r && workerRec(r.active);
        if (w && w.agent && typeof w.agent.bgfetch === 'function') w.agent.bgfetch(rec, kind);
    }
} });
handlerAttr(ServiceWorkerRegistration.prototype, 'updatefound');
method(ServiceWorkerRegistration.prototype, 'update', 0, function () {
    if (!isReg(this)) return P.reject(TE('Illegal invocation'));
    var d = REG_ID.get(this), r = hub().regs[d.id], self = this;
    if (!r || r.gone) return P.reject(DE('InvalidStateError', "Failed to update a ServiceWorker: The registration is uninstalling."));
    var newest = newestOf(r);
    if (!newest) return P.reject(DE('InvalidStateError', "Failed to update a ServiceWorker for scope ('" + r.scope + "'): no worker."));
    if (KIND === 3 && newest.state === 'installing') return P.resolve(self);
    return job(function () { return update(r, newest.scriptURL, newest.type, false); }).then(function () { syncReg(d.id); return self; });
});
method(ServiceWorkerRegistration.prototype, 'unregister', 0, function () {
    if (!isReg(this)) return P.reject(TE('Illegal invocation'));
    var r = hub().regs[REG_ID.get(this).id];
    if (!r) return P.resolve(false);
    return unregister(r);
});
/* NavigationPreloadManager (Service Workers 3.6) */
var NPM = new WeakMap();
function NavigationPreloadManager() { throw TE('Illegal constructor'); }
iface('NavigationPreloadManager', NavigationPreloadManager, null);
(function () {
    var NP = NavigationPreloadManager.prototype;
    var stOf = function (o) {
        var d = NPM.get(o);
        if (!d) throw TE('Illegal invocation');
        var r = hub().regs[d.id];
        return { r: r, st: r ? (r.np || (r.np = { enabled: false, headerValue: 'true' })) : d.local };
    };
    var act = function (o, f) {
        try {
            var x = stOf(o);
            if (!x.r || !x.r.active) return P.reject(DE('InvalidStateError', 'The registration has no active worker.'));
            f(x.st);
            return P.resolve(undefined);
        } catch (e) { return P.reject(e); }
    };
    method(NP, 'enable', 0, function enable() { return act(this, function (st) { st.enabled = true; }); });
    method(NP, 'disable', 0, function disable() { return act(this, function (st) { st.enabled = false; }); });
    method(NP, 'setHeaderValue', 1, function setHeaderValue(v) {
        var self = this;
        if (arguments.length < 1) return P.reject(TE("Failed to execute 'setHeaderValue': 1 argument required."));
        v = String(v);
        /* (a ByteString that is a header value) */
        for (var i = 0; i < v.length; i++) if (v.charCodeAt(i) > 255) return P.reject(TE("Failed to execute 'setHeaderValue': The value is not a ByteString."));
        if (/[\0\r\n]/.test(v) || /^[ \t]|[ \t]$/.test(v)) return P.reject(TE("Failed to execute 'setHeaderValue': The value is not a valid header value."));
        try { stOf(self); } catch (e) { return P.reject(e); }
        return act(self, function (st) { st.headerValue = v; });
    });
    method(NP, 'getState', 0, function getState() {
        try { var st = stOf(this).st; return P.resolve({ enabled: !!st.enabled, headerValue: st.headerValue }); } catch (e) { return P.reject(e); }
    });
})();
function navPreload(id) {
    /* (the registration's record holds the state: its worker's navigation fetch events see it, __cyberSwNavigate) */
    var o = Object.create(NavigationPreloadManager.prototype);
    NPM.set(o, { id: id, local: { enabled: false, headerValue: 'true' } });
    return o;
}
/* (a registration object's slots as its record has them now: what a job's promise resolves with) */
function syncReg(id) {
    var o = REGO.get(id), r = hub().regs[id];
    if (!o || !r) return o || null;
    var d = REG_ID.get(o);
    d.installing = swObject(r.installing); d.waiting = swObject(r.waiting); d.active = swObject(r.active);
    return o;
}
function regObject(id) {
    if (!id) return null;
    var o = REGO.get(id);
    var r = hub().regs[id];
    if (!o) {
        if (!r) return null;
        o = Reflect.construct(ET, [], ServiceWorkerRegistration);
        REG_ID.set(o, { id: id, scope: r.scope, uvc: r.updateViaCache, installing: swObject(r.installing), waiting: swObject(r.waiting), active: swObject(r.active) });
        REGO.set(id, o);
    }
    return o;
}
/* (this realm's task for a change: attributes updated, then the events) */
function onNotify(kind, a, b) {
    later(function () {
        if (kind === 'state') {
            var o = SWO.get(a);
            if (o) { var d = SW_ID.get(o); if (d.state !== b) { d.state = b; fire(o, new global.Event('statechange')); } }
            if (b === 'activated' || b === 'redundant') checkReady();
        } else if (kind === 'reg') {
            var ro = REGO.get(a), r = hub().regs[a];
            if (ro) {
                var d2 = REG_ID.get(ro);
                if (r) { d2.installing = swObject(r.installing); d2.waiting = swObject(r.waiting); d2.active = swObject(r.active); }
                else { d2.installing = d2.waiting = d2.active = null; }
            }
            checkReady();
        } else if (kind === 'updatefound') {
            var ro2 = REGO.get(a);
            if (ro2) fire(ro2, new global.Event('updatefound'));
        } else if (kind === 'ready') checkReady();
        else if (kind === 'controller') setControllerHere(a);
    });
}
var readyHooks = [];
function checkReady() { readyHooks.slice().forEach(function (f) { f(); }); }

/* (the source a message from here has: this window's client, or this worker) */
function sourceForMessage() {
    if (KIND === 3) return { worker: selfWorkerId };
    var c = clientHere();
    return c ? { client: c.id } : null;
}

/* ================================================================ a window: navigator.serviceWorker */
var clientAgent = null, selfWorkerId = 0;
function clientHere() {
    if (KIND !== 0 || !global.document) return null;
    if (clientAgent) return clientAgent;
    var d = global.document;
    var agent = clientAgent = {
        id: (global.crypto && global.crypto.randomUUID) ? global.crypto.randomUUID() : 'c' + uid(),
        origin: myOrigin(), controller: null, type: 'window',
        url: function () { return String(d.URL); },
        frameType: function () { try { return !win || win === win.top ? 'top-level' : 'nested'; } catch (e) { return 'nested'; } },
        visibility: function () { try { return d.visibilityState || 'visible'; } catch (e) { return 'visible'; } },
        focused: function () { try { return d.hasFocus(); } catch (e) { return false; } },
        alive: function () { try { return !!global.document && (!win || win === win.top || !!win.frameElement || !win.closed); } catch (e) { return false; } },
        notify: onNotify,
        deliver: function (data, fromWorker, ports) {
            later(function () {
                var c = container();
                var ev = new global.MessageEvent('message', { data: data, origin: myOrigin(), source: swObject(fromWorker), ports: (ports || []).filter(function (p) { return Object.prototype.toString.call(p) === '[object MessagePort]'; }) });
                /* (the client message queue: enabled by startMessages, onmessage, or the document having been parsed) */
                if (c.__started || d.readyState !== 'loading') fire(c, ev); else (c.__queue || (c.__queue = [])).push(ev);
            });
        },
        navigateTo: function (url) { try { global.location.href = url; } catch (e) { } }
    };
    /* (a document in scope of an active registration is controlled from its start: HTML/SW "the client's active service worker") */
    var url = agent.url();
    var r = /^https?:/.test(url) ? matchReg(url) : null;
    if (!r && win && win.parent && win.parent !== win && /^(about|blob|data):/.test(url)) {
        try { var pc = win.parent.navigator.serviceWorker && win.parent.navigator.serviceWorker.controller; if (pc) agent.controller = SW_ID.get(pc) ? SW_ID.get(pc).id : null; } catch (e) { }
    }
    if (r && r.active && !r.uninstalling) agent.controller = r.active;
    hub().clients.push(agent);
    return agent;
}
var cont = null;
function ServiceWorkerContainer() { throw TE("Failed to construct 'ServiceWorkerContainer': Illegal constructor"); }
iface('ServiceWorkerContainer', ServiceWorkerContainer, ET);
var isCont = function (o) { return o != null && o === cont; };
function setControllerHere(wid) {
    var c = container();
    var was = c.__controller;
    c.__controller = wid;
    if (was !== wid) fire(c, new global.Event('controllerchange'));
}
function container() {
    if (cont) return cont;
    cont = Reflect.construct(ET, [], ServiceWorkerContainer);
    var a = clientHere();
    cont.__controller = a ? a.controller : null;
    return cont;
}
/* (ready: a promise attribute, what it is called on not a container a rejected promise, Web IDL) */
getters(ServiceWorkerContainer.prototype, {
    controller: function () { var a = clientHere(); var w = a && a.controller ? workerRec(a.controller) : null; return w && w.state !== 'redundant' ? swObject(w.id) : null; },
    ready: function () {
        if (this.__ready) return this.__ready;
        var self = this, url = clientHere() ? clientHere().url() : String(global.location.href);
        this.__ready = new P(function (resolve) {
            var check = function () {
                var r = matchReg(url);
                if (r && r.active) { readyHooks = readyHooks.filter(function (f) { return f !== check; }); var ro = regObject(r.id); var d = REG_ID.get(ro); d.active = swObject(r.active); resolve(ro); }
            };
            readyHooks.push(check);
            check();
        });
        return this.__ready;
    }
}, isCont);
(function () {
    var d = Object.getOwnPropertyDescriptor(ServiceWorkerContainer.prototype, 'ready'), og = d.get;
    var g = { ready: function () { if (!isCont(this)) return P.reject(TE('Illegal invocation')); return og.call(this); } }.ready;
    Object.defineProperty(g, 'name', { value: 'get ready' });
    d.get = g;
    Object.defineProperty(ServiceWorkerContainer.prototype, 'ready', d);
})();
handlerAttr(ServiceWorkerContainer.prototype, 'controllerchange');
handlerAttr(ServiceWorkerContainer.prototype, 'messageerror');
/* (onmessage: setting it starts the client message queue, as startMessages()) */
(function () {
    var key = Symbol('onmessage');
    Object.defineProperty(ServiceWorkerContainer.prototype, 'onmessage', { enumerable: true, configurable: true,
        get: function () { if (!ServiceWorkerContainer.prototype.isPrototypeOf(this)) throw TE('Illegal invocation'); return this[key] || null; },
        set: function (f) {
            if (!ServiceWorkerContainer.prototype.isPrototypeOf(this)) throw TE('Illegal invocation');
            var old = this[key];
            if (old && old.__l) this.removeEventListener('message', old.__l);
            if (typeof f === 'function') {
                var self = this, l = function (e) { f.call(self, e); };
                Object.defineProperty(f, '__l', { value: l, configurable: true });
                this[key] = f;
                this.addEventListener('message', l);
                this.startMessages();
            } else this[key] = null;
        } });
    var d = Object.getOwnPropertyDescriptor(ServiceWorkerContainer.prototype, 'onmessage');
    Object.defineProperty(d.get, 'name', { value: 'get onmessage' });
    Object.defineProperty(d.set, 'name', { value: 'set onmessage' });
})();
method(ServiceWorkerContainer.prototype, 'startMessages', 0, function () {
    if (!ServiceWorkerContainer.prototype.isPrototypeOf(this)) throw TE('Illegal invocation');
    var self = this;
    if (self.__started) return;
    self.__started = true;
    var q = self.__queue || [];
    self.__queue = [];
    q.forEach(function (ev) { later(function () { fire(self, ev); }); });
});
function parseURLs(scriptURL, options, base, what) {
    var su, sc;
    try { su = new global.URL(scriptURL, base); } catch (e) { throw TE("Failed to " + what + " a ServiceWorker: The URL protocol of the script ('" + scriptURL + "') is not supported."); }
    if (!/^https?:$/.test(su.protocol)) throw TE("Failed to " + what + " a ServiceWorker: The URL protocol of the script ('" + su.href + "') is not supported.");
    if (/%2f|%5c/i.test(su.pathname)) throw TE("Failed to " + what + " a ServiceWorker: The provided scriptURL ('" + su.href + "') includes a disallowed escape character.");
    var scope = options && options.scope !== undefined ? options.scope : null;
    try { sc = scope === null ? new global.URL('./', su) : new global.URL(scope, base); } catch (e) { throw TE("Failed to " + what + " a ServiceWorker: The scope URL is invalid."); }
    if (!/^https?:$/.test(sc.protocol)) throw TE("Failed to " + what + " a ServiceWorker: The URL protocol of the scope ('" + sc.href + "') is not supported.");
    if (/%2f|%5c/i.test(sc.pathname)) throw TE("Failed to " + what + " a ServiceWorker: The provided scope ('" + sc.href + "') includes a disallowed escape character.");
    sc.hash = '';
    su.hash = '';
    return { script: su, scope: sc };
}
function baseURL() { try { return global.document ? global.document.baseURI : String(global.location.href); } catch (e) { return String(global.location.href); } }
method(ServiceWorkerContainer.prototype, 'register', 1, function (scriptURL, options) {
    if (!isCont(this)) return P.reject(TE('Illegal invocation'));
    if (arguments.length < 1) return P.reject(TE("Failed to execute 'register' on 'ServiceWorkerContainer': 1 argument required, but only 0 present."));
    var u;
    try {
        if (typeof global.__cyberTTCompliant === 'function') scriptURL = global.__cyberTTCompliant('TrustedScriptURL', scriptURL, 'ServiceWorkerContainer register', null);
        if (options !== undefined && options !== null && !isObj(options)) throw TE("Failed to execute 'register' on 'ServiceWorkerContainer': The provided value is not of type 'RegistrationOptions'.");
        var type = options && options.type !== undefined ? String(options.type) : 'classic';
        if (type !== 'classic' && type !== 'module') throw TE("Failed to execute 'register' on 'ServiceWorkerContainer': The provided value '" + type + "' is not a valid enum value of type WorkerType.");
        var uvc = options && options.updateViaCache !== undefined ? String(options.updateViaCache) : 'imports';
        if (['imports', 'all', 'none'].indexOf(uvc) < 0) throw TE("Failed to execute 'register' on 'ServiceWorkerContainer': The provided value '" + uvc + "' is not a valid enum value of type ServiceWorkerUpdateViaCache.");
        u = parseURLs(String(scriptURL), options, baseURL(), 'register');
        var org = myOrigin();
        if (u.script.origin !== org) throw DE('SecurityError', "Failed to register a ServiceWorker: The origin of the provided scriptURL ('" + u.script.origin + "') does not match the current origin ('" + org + "').");
        if (u.scope.origin !== org) throw DE('SecurityError', "Failed to register a ServiceWorker: The origin of the provided scope ('" + u.scope.origin + "') does not match the current origin ('" + org + "').");
        u.type = type;
        u.uvc = uvc;
    } catch (e) { return P.reject(e); }
    return register(u.script.href, u.scope.href, { type: u.type, updateViaCache: u.uvc }).then(function (id) {
        regObject(id);
        return syncReg(id);
    });
});
method(ServiceWorkerContainer.prototype, 'getRegistration', 0, function (clientURL) {
    if (!isCont(this)) return P.reject(TE('Illegal invocation'));
    var u;
    try { u = new global.URL(clientURL === undefined ? '' : String(clientURL), baseURL()); } catch (e) { return P.reject(TE("Failed to execute 'getRegistration' on 'ServiceWorkerContainer': The provided documentURL is invalid.")); }
    if (u.origin !== myOrigin()) return P.reject(DE('SecurityError', "Failed to execute 'getRegistration' on 'ServiceWorkerContainer': The origin of the provided documentURL ('" + u.origin + "') does not match the current origin ('" + myOrigin() + "')."));
    u.hash = '';
    return jobChain.then(function () { var r = matchReg(u.href); return r ? regObject(r.id) : undefined; });
});
method(ServiceWorkerContainer.prototype, 'getRegistrations', 0, function () {
    if (!isCont(this)) return P.reject(TE('Illegal invocation'));
    return jobChain.then(function () { return regsOf(myOrigin()).map(function (r) { return regObject(r.id); }); });
});

if (KIND === 1 || KIND === 2) {
    /* (worker_api.c's WorkerNavigator: its serviceWorker attribute this container) */
    Object.defineProperty(global, '__cyberSwContainer', { value: container, configurable: true });
    var WNP = global.WorkerNavigator && global.WorkerNavigator.prototype;
    if (WNP && !Object.getOwnPropertyDescriptor(WNP, "serviceWorker")) {
        var wsw = function () { if (!(this instanceof global.WorkerNavigator)) throw TE('Illegal invocation'); return container(); };
        Object.defineProperty(wsw, "name", { value: "get serviceWorker" });
        Object.defineProperty(WNP, "serviceWorker", { get: wsw, enumerable: true, configurable: true });
    }
}
if (KIND === 0) {
    var NavP = global.Navigator && global.Navigator.prototype;
    if (NavP) {
        var gsw = function () { if (!(this instanceof global.Navigator)) throw TE('Illegal invocation'); return container(); };
        Object.defineProperty(gsw, 'name', { value: 'get serviceWorker' });
        Object.defineProperty(NavP, 'serviceWorker', { get: gsw, set: undefined, enumerable: true, configurable: true });
        if (global.__cyberSecureOnly) global.__cyberSecureOnly.push([NavP, 'serviceWorker']);
    }
    /* (fetch.js: a request of a controlled window, the controller's fetch event first; null: none, the network) */
    Object.defineProperty(global, '__cyberSwFetch', { configurable: true, value: function (req) {
        if (!SH.sw || !Object.keys(SH.sw.regs).length) return null;
        var a = clientAgent || clientHere();
        if (!a || !a.controller) return null;
        var w = workerRec(a.controller);
        if (!w || !w.agent || !w.agent.hasFetch() || w.state === 'redundant') return null;
        var rec = F.cacheRequest(req);
        if (rec.referrer === 'client') { try { rec.referrer = new global.URL(a.url()); } catch (e) { } }
        if (typeof F.swPrepare === 'function') F.swPrepare(rec);
        return P.resolve().then(function () { return w.agent.fetch(rec, a.id, ''); });
    } });
    /* (frame_api.c: a frame's navigation to url, a service worker's to answer when one is active for it: true, and
     * __cyberSwNavDone(frameId, ...) once it has) */
    Object.defineProperty(global, '__cyberSwNavigate', { configurable: true, value: function (url, fid, ref, pol, method, body, ctype, origin, initOrigin) {
        if (!SH.sw || !Object.keys(SH.sw.regs).length) return false;
        var r = matchReg(String(url));
        if (!r || !r.active || r.uninstalling) return false;
        var w = workerRec(r.active);
        if (!w || !w.agent || !w.agent.hasFetch() || w.state === 'redundant') return false;
        var done = global.__cyberSwNavDone;
        if (typeof done !== 'function') return false;
        var rec;
        try {
            rec = F.cacheRequest(method === 'POST' ? new global.Request(String(url), { method: 'POST', body: body, headers: ctype ? { 'Content-Type': ctype } : {} })
                                                   : new global.Request(String(url)));
        } catch (e) { return false; }
        rec.mode = 'navigate'; rec.destination = 'iframe'; rec.credentials = 'include'; rec.redirect = 'manual';
        if (origin) rec.origin = origin;
        else if (initOrigin) rec.origin = initOrigin;
        if (typeof ref === 'string') {
            try { rec.referrer = ref ? new global.URL(ref) : 'no-referrer'; } catch (e) { rec.referrer = 'no-referrer'; }
            rec.referrerPolicy = pol || 'strict-origin-when-cross-origin';
        } else if (rec.referrer === 'client') { try { rec.referrer = new global.URL(String(global.document.URL)); } catch (e) { } }
        if (typeof F.swPrepare === 'function') F.swPrepare(rec);
        var npv = r.np && r.np.enabled ? r.np.headerValue : null;
        P.resolve().then(function () { return w.agent.fetch(rec, '', 'c' + uid(), npv); }).then(function (res) {
            if (!res) { done(fid, 0); return; }
            if (res.error || !res.res) { done(fid, -1); return; }
            var x = res.res;
            var hs = (x.headerList || []).map(function (h) { return h[0] + ': ' + h[1]; }).join('\r\n') + '\r\n';
            var bytes = x.cachedBytes ? new Uint8Array(x.cachedBytes) : new Uint8Array(0);
            var ab = bytes.buffer.byteLength === bytes.length ? bytes.buffer : bytes.slice().buffer;
            done(fid, x.status || 200, hs, ab);
        }, function () { done(fid, -1); });
        return true;
    } });
    /* (a document's first script: decided whether it is controlled, its client in place) */
    var prevBefore = global.__cyberBeforeParserScript;
    global.__cyberBeforeParserScript = function () {
        try { if (SH.sw && Object.keys(SH.sw.regs).length) clientHere(); } catch (e) { }
        return typeof prevBefore === 'function' ? prevBefore.apply(this, arguments) : undefined;
    };
}

/* (ServiceWorkerRegistration.showNotification and getNotifications: the notifications a registration shows, kept by
 * its scope; the permission needed, the options checked as Notification's constructor checks them) */
(function () {
    var RP = global.ServiceWorkerRegistration && global.ServiceWorkerRegistration.prototype;
    if (!RP || Object.getOwnPropertyDescriptor(RP, 'showNotification')) return;
    var SHN = SH.notifications || (SH.notifications = {});
    var op = function (n, len, f) {
        Object.defineProperty(f, 'name', { value: n });
        Object.defineProperty(f, 'length', { value: len });
        Object.defineProperty(RP, n, { value: f, writable: true, enumerable: true, configurable: true });
    };
    op('showNotification', 1, function (title, options) {
        if (!(this instanceof global.ServiceWorkerRegistration)) return Promise.reject(new TypeError('Illegal invocation'));
        if (arguments.length < 1) return Promise.reject(new TypeError("Failed to execute 'showNotification' on 'ServiceWorkerRegistration': 1 argument required, but only 0 present."));
        var N = global.Notification;
        if (typeof N !== 'function') return Promise.reject(new TypeError('Notifications are not supported.'));
        if (N.permission !== 'granted') return Promise.reject(new TypeError("Failed to execute 'showNotification' on 'ServiceWorkerRegistration': No notification permission has been granted for this origin."));
        if (!this.active) return Promise.reject(new TypeError("Failed to execute 'showNotification' on 'ServiceWorkerRegistration': No active registration available on the ServiceWorkerRegistration."));
        var o = options === undefined || options === null ? {} : options;
        global.__cyberNotifInternal = true;
        try { var probe = new N(String(title), o); probe.close(); } catch (e) { return Promise.reject(e); } finally { global.__cyberNotifInternal = false; }
        var list = SHN[this.scope] || (SHN[this.scope] = []);
        var tag = o.tag === undefined ? '' : String(o.tag);
        if (tag) for (var i = list.length - 1; i >= 0; i--) if (list[i].tag === tag) list.splice(i, 1);
        list.push({ title: String(title), options: o, tag: tag });
        return Promise.resolve(undefined);
    });
    op('getNotifications', 0, function (filter) {
        if (!(this instanceof global.ServiceWorkerRegistration)) return Promise.reject(new TypeError('Illegal invocation'));
        var tag = filter && filter.tag !== undefined ? String(filter.tag) : '';
        var N = global.Notification, list = SHN[this.scope] || [], scope = this.scope;
        var out = list.filter(function (x) { return !tag || x.tag === tag; }).map(function (x) {
            global.__cyberNotifInternal = true;
            var n;
            try { n = new N(x.title, x.options); } finally { global.__cyberNotifInternal = false; }
            /* (closed: gone from the registration's list) */
            var c = n.close;
            Object.defineProperty(n, 'close', { configurable: true, value: function () { var l = SHN[scope] || []; var at = l.indexOf(x); if (at >= 0) l.splice(at, 1); return c.call(n); } });
            return n;
        });
        return Promise.resolve(out);
    });
})();
/* (ServiceWorkerRegistration.index: Content Index, the IDL bundle's, idl_apis3_impl.js) */
(function () {
    var RP = global.ServiceWorkerRegistration && global.ServiceWorkerRegistration.prototype;
    if (!RP || Object.getOwnPropertyDescriptor(RP, 'index')) return;
    var g = function () {
        if (!(this instanceof global.ServiceWorkerRegistration)) throw new TypeError('Illegal invocation');
        void global.ContentIndex;
        return typeof global.__cyberContentIndex === 'function' ? global.__cyberContentIndex(this) : undefined;
    };
    Object.defineProperty(g, 'name', { value: 'get index' });
    Object.defineProperty(RP, 'index', { get: g, enumerable: true, configurable: true });
})();
/* ================================================================ events */
var EXT = new WeakMap();
function ExtendableEvent(type, init) {
    if (!new.target) throw TE("Failed to construct 'ExtendableEvent': Please use the 'new' operator");
    if (arguments.length < 1) throw TE("Failed to construct 'ExtendableEvent': 1 argument required, but only 0 present.");
    var self = Reflect.construct(global.Event, [type, init], new.target);
    EXT.set(self, { promises: [], pending: 0, dispatching: false, active: true });
    return self;
}
iface('ExtendableEvent', ExtendableEvent, global.Event);
method(ExtendableEvent.prototype, 'waitUntil', 1, function (p) {
    var d = EXT.get(this);
    if (!d) throw TE('Illegal invocation');
    if (arguments.length < 1) throw TE("Failed to execute 'waitUntil' on 'ExtendableEvent': 1 argument required, but only 0 present.");
    if (!this.isTrusted) throw DE('InvalidStateError', "Failed to execute 'waitUntil' on 'ExtendableEvent': The event handler is not trusted.");
    if (!d.active) throw DE('InvalidStateError', "Failed to execute 'waitUntil' on 'ExtendableEvent': The event handler is already finished and no extend lifetime promises are outstanding.");
    d.pending++;
    var q = P.resolve(p);
    d.promises.push(q);
    q.then(function () { d.pending--; }, function () { d.pending--; }).then(function () { P.resolve().then(function () { if (!d.pending && !d.dispatching) d.active = false; }); });
});
/* (dispatched: its extend lifetime promises, settled) */
function dispatchExtendable(target, ev) {
    var d = EXT.get(ev);
    d.dispatching = true;
    fire(target, ev);
    d.dispatching = false;
    P.resolve().then(function () { if (!d.pending) d.active = false; });
    return d;
}
function settled(d) {
    var all = function () {
        var n = d.promises.length;
        return P.all(d.promises.map(function (p) { return p.then(function () { return true; }, function () { return false; }); })).then(function (rs) {
            if (d.promises.length > n) return all();
            return rs.every(Boolean);
        });
    };
    return all();
}
var MSG = new WeakMap();
function ExtendableMessageEvent(type, init) {
    if (!new.target) throw TE("Failed to construct 'ExtendableMessageEvent': Please use the 'new' operator");
    if (arguments.length < 1) throw TE("Failed to construct 'ExtendableMessageEvent': 1 argument required, but only 0 present.");
    var self = Reflect.construct(ExtendableEvent, [type, init], new.target);
    var o = init || {};
    MSG.set(self, { data: o.data === undefined ? null : o.data, origin: o.origin === undefined ? '' : String(o.origin), lastEventId: o.lastEventId === undefined ? '' : String(o.lastEventId),
                    source: o.source === undefined ? null : o.source, ports: Object.freeze(Array.from(o.ports || [])) });
    return self;
}
iface('ExtendableMessageEvent', ExtendableMessageEvent, ExtendableEvent);
getters(ExtendableMessageEvent.prototype, {
    data: function () { return MSG.get(this).data; }, origin: function () { return MSG.get(this).origin; },
    lastEventId: function () { return MSG.get(this).lastEventId; }, source: function () { return MSG.get(this).source; },
    ports: function () { return MSG.get(this).ports; }
}, function (o) { return MSG.has(o); });
var FE = new WeakMap();
function FetchEvent(type, init) {
    if (!new.target) throw TE("Failed to construct 'FetchEvent': Please use the 'new' operator");
    if (arguments.length < 2) throw TE("Failed to construct 'FetchEvent': 2 arguments required, but only " + arguments.length + ' present.');
    if (!isObj(init) || !(init.request instanceof global.Request)) throw TE("Failed to construct 'FetchEvent': Failed to read the 'request' property from 'FetchEventInit': Required member is undefined.");
    var self = Reflect.construct(ExtendableEvent, [type, init], new.target);
    var hres, hrej;
    var handled = new P(function (a, b) { hres = a; hrej = b; });
    handled.catch(function () { });
    FE.set(self, { request: init.request, clientId: init.clientId === undefined ? '' : String(init.clientId),
                   resultingClientId: init.resultingClientId === undefined ? '' : String(init.resultingClientId),
                   replacesClientId: init.replacesClientId === undefined ? '' : String(init.replacesClientId),
                   preloadResponse: init.preloadResponse !== undefined ? P.resolve(init.preloadResponse) : P.resolve(undefined),
                   handled: handled, hres: hres, hrej: hrej, respond: null, waitTo: false });
    return self;
}
iface('FetchEvent', FetchEvent, ExtendableEvent);
/* (the service worker's events: [Exposed=ServiceWorker], none on a window's or other worker's global) */
if (KIND !== 3) ['ExtendableEvent', 'ExtendableMessageEvent', 'FetchEvent'].forEach(function (n) { try { delete global[n]; } catch (e) { } });
getters(FetchEvent.prototype, {
    request: function () { return FE.get(this).request; }, clientId: function () { return FE.get(this).clientId; },
    resultingClientId: function () { return FE.get(this).resultingClientId; }, replacesClientId: function () { return FE.get(this).replacesClientId; },
    preloadResponse: function () { return FE.get(this).preloadResponse; }, handled: function () { return FE.get(this).handled; }
}, function (o) { return FE.has(o); });
method(FetchEvent.prototype, 'respondWith', 1, function (r) {
    var d = FE.get(this);
    if (!d) throw TE('Illegal invocation');
    if (arguments.length < 1) throw TE("Failed to execute 'respondWith' on 'FetchEvent': 1 argument required, but only 0 present.");
    if (!this.isTrusted) throw DE('InvalidStateError', "Failed to execute 'respondWith' on 'FetchEvent': The event is not trusted.");
    if (d.respond || !d.dispatching) throw DE('InvalidStateError', "Failed to execute 'respondWith' on 'FetchEvent': The event has already been responded to.");
    var p = P.resolve(r);
    d.respond = p;
    this.waitUntil(p);
    this.stopImmediatePropagation();
});

/* ================================================================ a service worker's own global */
if (KIND === 3) (function () {
    var me = null;
    var CLIENTS = new Map(), CLIENT_ID = new WeakMap();
    function Client() { throw TE("Failed to construct 'Client': Illegal constructor"); }
    iface('Client', Client);
    function WindowClient() { throw TE("Failed to construct 'WindowClient': Illegal constructor"); }
    iface('WindowClient', WindowClient, Client);
    var isClient = function (o) { return CLIENT_ID.has(o); };
    getters(Client.prototype, {
        url: function () { return CLIENT_ID.get(this).url(); }, id: function () { return CLIENT_ID.get(this).id; },
        type: function () { return CLIENT_ID.get(this).type; }, frameType: function () { return CLIENT_ID.get(this).frameType(); },
        lifecycleState: function () { return 'active'; }
    }, isClient);
    getters(WindowClient.prototype, {
        visibilityState: function () { return CLIENT_ID.get(this).visibility(); }, focused: function () { return CLIENT_ID.get(this).focused(); },
        ancestorOrigins: function () { return Object.freeze([]); }
    }, isClient);
    method(Client.prototype, 'postMessage', 1, function (message, transfer) {
        if (!isClient(this)) throw TE('Illegal invocation');
        if (arguments.length < 1) throw TE("Failed to execute 'postMessage' on 'Client': 1 argument required, but only 0 present.");
        var a = CLIENT_ID.get(this);
        var ports = Array.isArray(transfer) ? transfer : transfer && isObj(transfer) && Array.isArray(transfer.transfer) ? transfer.transfer : [];
        var data = typeof global.structuredClone === 'function' ? global.structuredClone(message, { transfer: ports }) : message;
        a.deliver(data, selfWorkerId, ports);
    });
    method(WindowClient.prototype, 'focus', 0, function () { return P.resolve(this); });
    method(WindowClient.prototype, 'navigate', 1, function (url) {
        var a = CLIENT_ID.get(this), self = this;
        var u;
        try { u = new global.URL(String(url), String(global.location.href)).href; } catch (e) { return P.reject(TE("Failed to execute 'navigate' on 'WindowClient': The URL is invalid.")); }
        if (a.controller !== selfWorkerId) return P.reject(TE("Failed to execute 'navigate' on 'WindowClient': This service worker is not the client's active service worker."));
        a.navigateTo(u);
        return new P(function (res) { global.setTimeout(function () { res(a.alive() && a.url() === u ? self : null); }, 50); });
    });
    function clientObj(a) {
        var o = CLIENTS.get(a.id);
        if (!o) { o = Object.create(a.type === 'window' ? WindowClient.prototype : Client.prototype); CLIENT_ID.set(o, a); CLIENTS.set(a.id, o); }
        return o;
    }
    function Clients() { throw TE("Failed to construct 'Clients': Illegal constructor"); }
    iface('Clients', Clients);
    var clientsObj = Object.create(Clients.prototype);
    method(Clients.prototype, 'get', 1, function (id) {
        var hit = null;
        liveClients().forEach(function (a) { if (a.id === String(id) && a.origin === myOrigin()) hit = a; });
        return P.resolve(hit ? clientObj(hit) : undefined);
    });
    method(Clients.prototype, 'matchAll', 0, function (options) {
        var o = options || {}, inc = !!o.includeUncontrolled, type = o.type === undefined ? 'window' : String(o.type);
        if (['window', 'worker', 'sharedworker', 'all'].indexOf(type) < 0) return P.reject(TE("Failed to execute 'matchAll' on 'Clients': The provided value '" + type + "' is not a valid enum value of type ClientType."));
        var list = liveClients().filter(function (a) {
            if (a.origin !== myOrigin()) return false;
            if (type !== 'all' && a.type !== type) return false;
            return inc || a.controller === selfWorkerId;
        });
        /* (focused ones first, then by creation) */
        list = list.filter(function (a) { return a.focused(); }).concat(list.filter(function (a) { return !a.focused(); }));
        return P.resolve(list.map(clientObj));
    });
    method(Clients.prototype, 'openWindow', 1, function () { return P.reject(DE('InvalidAccessError', "Failed to execute 'openWindow' on 'Clients': Not allowed to open a window.")); });
    method(Clients.prototype, 'claim', 0, function () {
        var w = workerRec(selfWorkerId);
        var r = w ? hub().regs[w.regId] : null;
        if (!w || !r || r.active !== w.id || (w.state !== 'activating' && w.state !== 'activated'))
            return P.reject(DE('InvalidStateError', "Failed to execute 'claim' on 'Clients': Only the active worker can claim clients."));
        liveClients().forEach(function (a) {
            if (a.origin !== myOrigin()) return;
            var m = matchReg(a.url());
            if (m !== r || a.controller === w.id) return;
            a.controller = w.id;
            try { a.notify('controller', w.id); } catch (e) { }
        });
        return P.resolve();
    });

    /* (worker_api.c's setup, once the global is a ServiceWorkerGlobalScope: its members on that prototype) */
    Object.defineProperty(global, '__cyberSwSetup', { configurable: true, value: function () {
        var GS = global.ServiceWorkerGlobalScope;
        var GSP = GS ? GS.prototype : Object.getPrototypeOf(global);
        /* (while its script first runs, the worker being started: its registration is self.registration already) */
        var selfId = function () {
            if (selfWorkerId) return selfWorkerId;
            var h = hub(), here = String(global.location.href);
            for (var i = 0; i < h.starting.length; i++) { var c = workerRec(h.starting[i]); if (c && c.scriptURL === here) return c.id; }
            return 0;
        };
        var regGet = function () { var w = workerRec(selfId()); return w ? regObject(w.regId) : null; };
        getters(GSP, {
            clients: function () { return clientsObj; },
            registration: function () { return regGet(); },
            serviceWorker: function () { return swObject(selfId()); },
            cookieStore: function () { return global.__cyberCookieStore || undefined; }
        });
        ['install', 'activate', 'fetch', 'message', 'messageerror'].forEach(function (t) { handlerAttr(GSP, t); });
        method(GSP, 'skipWaiting', 0, function () {
            var w = workerRec(selfWorkerId);
            if (!w) return P.resolve();
            w.skip = true;
            var r = hub().regs[w.regId];
            if (r && r.waiting === w.id) later(function () { tryActivate(r); });
            return P.resolve();
        });
        } });
    var fetchListeners = 0;
    var origAdd = global.addEventListener;
    /* (whether it has fetch listeners, as the "has ever been evaluated" set of event types: a fetch handler) */
    var hasFetch = function () { return fetchListeners > 0 || typeof global.onfetch === 'function'; };
    if (typeof origAdd === 'function') {
        global.addEventListener = function (type, l, o) { if (String(type) === 'fetch' && l) fetchListeners++; return origAdd.call(this, type, l, o); };
    }
    Object.defineProperty(global, '__cyberSwEvaluated', { configurable: true, value: function (ok) {
        var h = hub(), here = String(global.location.href), id = 0;
        for (var i = 0; i < h.starting.length && !id; i++) { var c = workerRec(h.starting[i]); if (c && c.scriptURL === here) { id = c.id; h.starting.splice(i, 1); } }
        var w = workerRec(id);
        if (!w) return;
        selfWorkerId = id;
        me = w;
        w.agent = {
            notify: onNotify,
            hasFetch: hasFetch,
            terminate: function () { },
            lifecycle: function (type) {
                var ev = new ExtendableEvent(type);
                var d = dispatchExtendable(global, ev);
                return settled(d);
            },
            /* (a background fetch: its requests fetched by this worker, then backgroundfetchsuccess, -fail or -abort with
             * the registration, its records unavailable once the event's lifetime promises settle) */
            bgfetch: function (rec, kind) {
                var fireIt = function (type) {
                    var ev = new ExtendableEvent(type);
                    var reg = typeof global.__cyberBgFetchReg === 'function' ? global.__cyberBgFetchReg(rec) : null;
                    Object.defineProperty(ev, 'registration', { value: reg, enumerable: true, configurable: true });
                    if (type !== 'backgroundfetchabort') {
                        var uiDone = false;
                        Object.defineProperty(ev, 'updateUI', { configurable: true, writable: true, value: function updateUI() {
                            if (!ev.isTrusted) return P.reject(DE('InvalidStateError', 'The event is not trusted.'));
                            if (uiDone) return P.reject(DE('InvalidStateError', 'updateUI may only be called once.'));
                            var dd = EXT.get(ev);
                            if (!dd || !dd.active) return P.reject(DE('InvalidStateError', 'The event is no longer active.'));
                            uiDone = true;
                            return P.resolve(undefined);
                        } });
                    }
                    var d = dispatchExtendable(global, ev);
                    settled(d).then(function () { rec.recordsAvailable = false; rec.done = true; });
                };
                if (kind === 'abort') { fireIt('backgroundfetchabort'); return; }
                P.all(rec.requests.map(function (q) {
                    return global.fetch(q.url, { method: q.method, headers: q.headers, mode: q.mode, credentials: q.credentials, body: q.body })
                        .then(function (res) { return res; }, function () { return null; });
                })).then(function (resps) {
                    rec.responses = resps;
                    if (rec.aborted) return;
                    var reason = resps.some(function (x) { return !x; }) ? 'fetch-error' : resps.some(function (x) { return !x.ok; }) ? 'bad-status' : '';
                    var sizes = resps.map(function (x) { return x ? +(x.headers.get('content-length') || 0) : 0; });
                    rec.downloaded = sizes.reduce(function (a, b) { return a + b; }, 0);
                    if (!reason && rec.downloadTotal && rec.downloaded > rec.downloadTotal) reason = 'download-total-exceeded';
                    rec.result = reason ? 'failure' : 'success';
                    rec.failureReason = reason;
                    fireIt(reason ? 'backgroundfetchfail' : 'backgroundfetchsuccess');
                });
            },
            message: function (data, src, ports) {
                var source = null;
                if (src && src.client) { liveClients().forEach(function (a) { if (a.id === src.client) source = clientObj(a); }); }
                else if (src && src.worker) source = swObject(src.worker);
                var ev = new ExtendableMessageEvent('message', { data: data, origin: src && src.client ? (function () { var o = null; liveClients().forEach(function (a) { if (a.id === src.client) o = a.origin; }); return o || myOrigin(); })() : myOrigin(), source: source, ports: (ports || []).filter(function (p) { return Object.prototype.toString.call(p) === '[object MessagePort]'; }) });
                dispatchExtendable(global, ev);
            },
            /* (a fetch event for a client's request: { res: a response record } its answer, { error } a network error, null the network's) */
            fetch: function (rec, clientId, resultingId, preloadHeader) {
                var req = F.makeRequest(rec);
                /* (navigation preload: the navigation's request to the network meanwhile, with its header) */
                var pre;
                if (typeof preloadHeader === 'string' && rec.mode === 'navigate') {
                    var u0 = rec.urlList[rec.urlList.length - 1], rf = rec.referrer;
                    var rfs = rf && typeof rf === 'object' && rf.href ? rf.href : '';
                    try { if (rfs && new global.URL(rfs).origin !== global.location.origin) rfs = ''; } catch (e) { rfs = ''; }
                    var npi = { headers: { 'Service-Worker-Navigation-Preload': preloadHeader, 'Upgrade-Insecure-Requests': '1' }, credentials: 'include',
                                redirect: 'manual', referrer: rfs, referrerPolicy: 'unsafe-url' };
                    npi[Symbol.for('cyber.navpreload')] = { destination: rec.destination, origin: rec.origin && rec.origin !== 'client' ? rec.origin : null,
                                                            referrer: rf && typeof rf === 'object' ? rf : null, referrerPolicy: rec.referrerPolicy || '' };
                    pre = global.fetch(String(u0 && u0.href || u0), npi);
                    pre.catch(function () { });
                }
                var ev = new FetchEvent('fetch', { request: req, clientId: clientId, resultingClientId: resultingId, cancelable: true, preloadResponse: pre });
                var d = FE.get(ev);
                d.dispatching = true;
                dispatchExtendable(global, ev);
                d.dispatching = false;
                if (!d.respond) { d.hres(); return null; }
                return d.respond.then(function (res) {
                    if (!(res instanceof global.Response)) throw TE('not a Response');
                    if (res.bodyUsed) throw TE('body used');
                    if (res.type === 'error') return { error: true };
                    return F.cacheResponse(res).then(function (r) { d.hres(); return { res: r }; });
                }).then(null, function (e) { d.hrej(e); return { error: true }; });
            }
        };
        if (w.onEvaluated) w.onEvaluated(ok);
    } });
})();

})(typeof globalThis !== 'undefined' ? globalThis : this, typeof window !== 'undefined' ? window : undefined);
