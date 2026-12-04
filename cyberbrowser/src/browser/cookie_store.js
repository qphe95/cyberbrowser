/*
 * cookie_store.js - the Cookie Store API (WICG): CookieStore (window.cookieStore, a service worker's cookieStore),
 * CookieChangeEvent, ExtendableCookieChangeEvent, CookieStoreManager (registration.cookies).  The cookies are the
 * jar's that document.cookie reads (platform_api.c __cyberCookieList: each field of each; __cyberCookieWrite: a line as
 * script writes one).  A window's change events come from comparing what it sees before and after anything that may
 * change it (its own calls, document.cookie writes, a fetch's response).  Installed by platform_api_install
 * (fn(global, window)) after sw.js.
 */
(function (global, win) {
'use strict';
if (typeof global.CookieStore === 'function' || typeof global.__cyberCookieList !== 'function') return;
var KIND = global.__cyberRealmKind | 0;          /* (0 window, 1 dedicated, 2 shared, 3 service worker) */
if (KIND === 1 || KIND === 2) return;
var LIST = global.__cyberCookieList, WRITE = global.__cyberCookieWrite, GEN = global.__cyberCookieGen;
var ET = global.EventTarget, EV = global.Event;
var P = Promise;
function TE(m) { return new TypeError(m); }
function DE(name, m) { return new global.DOMException(m, name); }
function isObj(x) { return x !== null && (typeof x === 'object' || typeof x === 'function'); }
function iface(name, C, parent) {
    Object.defineProperty(C, 'name', { value: name, configurable: true });
    if (parent) { C.prototype = Object.create(parent.prototype); Object.setPrototypeOf(C, parent); }
    Object.defineProperty(C.prototype, 'constructor', { value: C, writable: true, configurable: true });
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
    Object.defineProperty(C, 'prototype', { writable: false, enumerable: false, configurable: false });
    Object.defineProperty(global, name, { value: C, writable: true, configurable: true });
    if (global.__cyberSecureOnly && !KIND) global.__cyberSecureOnly.push(name);
}
function method(proto, k, len, brand, iname, f) {
    var g = { [k]: function () {
        if (!brand(this)) return P.reject(TE("Failed to execute '" + k + "' on '" + iname + "': Illegal invocation"));
        try { return f.apply(this, arguments); } catch (e) { return P.reject(e); }
    } }[k];
    Object.defineProperty(g, 'length', { value: len });
    Object.defineProperty(proto, k, { value: g, writable: true, enumerable: true, configurable: true });
}
function getter(proto, k, brand, f) {
    var g = { [k]: function () { if (!brand(this)) throw TE('Illegal invocation'); return f.call(this); } }[k];
    Object.defineProperty(g, 'name', { value: 'get ' + k });
    Object.defineProperty(proto, k, { get: g, enumerable: true, configurable: true });
}
function usv(v) {
    var s = String(v);
    return typeof s.toWellFormed === 'function' ? s.toWellFormed() : s;
}
function utf8Len(s) {
    var n = 0;
    for (var i = 0; i < s.length; i++) {
        var c = s.charCodeAt(i);
        if (c < 0x80) n += 1;
        else if (c < 0x800) n += 2;
        else if (c >= 0xd800 && c < 0xdc00 && i + 1 < s.length) { n += 4; i++; }
        else n += 3;
    }
    return n;
}
/* (leading and trailing tabs and spaces off, as the jar parses a line) */
function normalize(s) { return s.replace(/^[\t ]+|[\t ]+$/g, ''); }
var BAD = /[\u0000-\u0008\u000a-\u001f;\u007f]/;

/* ---- the context: its URL, origin, host ---- */
function hereURL() {
    var h = String(global.location && global.location.href || '');
    return h.replace(/#.*$/, '');
}
function originOf() { try { return String((global.__cyberOriginGet ? global.__cyberOriginGet() : global.location.origin)); } catch (e) { return 'null'; } }
function host() { try { return new URL(hereURL()).hostname; } catch (e) { return ''; } }
function checkOrigin() {
    if (originOf() === 'null') throw DE('SecurityError', 'Access to the Cookie Store API is denied in this context.');
    if (!KIND && global.document && !global.document.defaultView) throw DE('InvalidStateError', 'The document is detached.');
}

/* ---- the jar ---- */
/* (the list as last read, kept while the jar says the same: callers only read it) */
var lastList = null, lastParsed = null;
function readAll(url) {
    var s = String(LIST(url || hereURL()) || '');
    if (!s) return [];
    if (s === lastList) return lastParsed;
    lastList = s;
    return lastParsed = s.split('\u001e').map(function (r) {
        var f = r.split('\u001f');
        return { name: f[0], value: f[1], domain: f[2], path: f[3], expires: +f[4] || 0, secure: f[5] === '1', hostOnly: f[6] === '1', sameSite: +f[7] || 0 };
    });
}
function item(c) { return { name: c.name, value: c.value }; }

/* ---- change events (a window's) ---- */
/* (the jar read for a diff only once the store has a change listener: before, no one sees the events, and each
 * read is a round trip to the network process, after every fetch (YouTube's home page: ~180 ms while loading)) */
var store = null, snap = null, pendingCheck = false, listening = false;
function listen() { if (!listening && !KIND) { listening = true; snap = readAll(); } }
function key(c) { return c.name + '\u001f' + c.domain + '\u001f' + c.path + '\u001f' + (c.hostOnly ? 1 : 0); }
function same(a, b) { return a.value === b.value && a.expires === b.expires && a.secure === b.secure && a.sameSite === b.sameSite; }
/* (the jar read again for the diff only when this process changed it (its writes, responses that set cookies)
 * or 5 s went by (another tab's, an expiry): each read a round trip to the network process, 45 ms right
 * before YouTube's watch page's load event, with the jar the same) */
var checkGen = -1, checkAt = 0;
function check() {
    if (KIND || !store || !listening) return;
    if (GEN) {
        var g = GEN(), t = Date.now();
        if (g === checkGen && t - checkAt < 5000) return;
        checkGen = g;
        checkAt = t;
    }
    var now = readAll(), prev = snap || [];
    snap = now;
    var old = Object.create(null), cur = Object.create(null);
    prev.forEach(function (c) { old[key(c)] = c; });
    now.forEach(function (c) { cur[key(c)] = c; });
    var changed = [], deleted = [];
    now.forEach(function (c) { var o = old[key(c)]; if (!o || !same(o, c)) changed.push(item(c)); });
    prev.forEach(function (c) { if (!cur[key(c)]) deleted.push({ name: c.name }); });
    if (!changed.length && !deleted.length) return;
    var target = store;
    global.setTimeout(function () {
        var e = new CookieChangeEvent('change', { changed: changed, deleted: deleted });
        if (global.__cyberDispatchTrusted) global.__cyberDispatchTrusted(target, e); else target.dispatchEvent(e);
    }, 0);
}
/* (soon: after the call that may have changed it, a burst of them read once: each read is a round trip to the
 * network process, and YouTube's home page writes document.cookie and asks the store again and again while
 * loading, ~190 ms of reads) */
function checkSoon() {
    if (KIND || !store || !listening || pendingCheck) return;
    pendingCheck = true;
    global.setTimeout(function () { pendingCheck = false; check(); }, 50);
}

/* ---- CookieStore ---- */
var REAL = new WeakSet();
function CookieStore() { throw TE('Illegal constructor'); }
iface('CookieStore', CookieStore, ET);
var CSP = CookieStore.prototype;
function isStore(x) { return REAL.has(x); }

function queryURL(options) {
    var url = hereURL();
    if (options && options.url !== undefined) {
        var parsed;
        try { parsed = new URL(usv(options.url), String(global.location.href)); } catch (e) { throw TE('Invalid URL'); }
        var bare = parsed.href.replace(/#.*$/, '');
        if (!KIND && bare !== url) throw TE('URL must match the document URL');
        if (parsed.origin !== originOf()) throw TE('URL must be same-origin');
        url = bare;
    }
    return url;
}
function getArgs(a, all) {
    var options = {}, name;
    if (a.length && !isObj(a[0]) && a[0] !== undefined && a[0] !== null) name = usv(a[0]);
    else if (a.length && a[0] !== undefined && a[0] !== null) {
        options = a[0];
        if (options.name !== undefined) name = usv(options.name);
    }
    if (!all && name === undefined && (!isObj(a[0]) || options.url === undefined)) throw TE('CookieStoreGetOptions must not be empty');
    return { name: name === undefined ? undefined : normalize(name), url: queryURL(options) };
}
function query(q) {
    checkSoon();
    return readAll(q.url).filter(function (c) { return q.name === undefined || c.name === q.name; }).map(item);
}
method(CSP, 'get', 0, isStore, 'CookieStore', function () {
    checkOrigin();
    var q = getArgs(arguments, false);
    var r = query(q);
    return P.resolve(r.length ? r[0] : null);
});
method(CSP, 'getAll', 0, isStore, 'CookieStore', function () {
    checkOrigin();
    var q = getArgs(arguments, true);
    return P.resolve(query(q));
});

/* (the line for name=value and its attributes, or a TypeError: Cookie Store "set a cookie") */
function cookieLine(name, value, expires, maxAge, domain, path, sameSite, partitioned) {
    name = normalize(name);
    value = normalize(value);
    if (BAD.test(name) || BAD.test(value)) throw TE('Cookie name or value contains an invalid character');
    if (name.indexOf('=') >= 0) throw TE("Cookie name must not contain '='");
    if (!name && value.indexOf('=') >= 0) throw TE("A nameless cookie's value must not contain '='");
    if (!name && !value) throw TE('Cookie name and value must not both be empty');
    if (!name && /^__(secure|host|http|host-http)-/i.test(value)) throw TE('A nameless cookie must not look like a prefixed name');
    if (/^__(host-)?http-/i.test(name)) throw TE('Script may not set an __Http- cookie');
    if (utf8Len(name) + utf8Len(value) > 4096) throw TE('Cookie name and value are too long');
    var h = host();
    var line = (name ? name + '=' : '') + value;
    if (domain !== null && domain !== undefined) {
        domain = usv(domain).toLowerCase();
        if (domain[0] === '.') throw TE("Cookie domain must not start with '.'");
        if (h !== domain && !(h.length > domain.length && h.slice(-domain.length - 1) === '.' + domain)) throw TE('Cookie domain must domain-match the current host');
        if (h !== domain && domain.indexOf('.') < 0) throw TE('Cookie domain must not be a public suffix');
        if (utf8Len(domain) > 1024) throw TE('Cookie domain is too long');
        if (/^__host-/i.test(name)) throw TE('An __Host- cookie must not have a domain');
        line += '; Domain=' + domain;
    }
    if (path === undefined || path === null) path = '/';
    path = usv(path);
    if (path && path[0] !== '/') throw TE("Cookie path must start with '/'");
    if (/^__host-/i.test(name) && path && path !== '/') throw TE("An __Host- cookie's path must be '/'");
    if (utf8Len(path) > 1024) throw TE('Cookie path is too long');
    if (path) line += '; Path=' + path;     /* (an empty one: the URL's default path) */
    if (expires !== null && expires !== undefined) {
        var t = +expires;
        if (!isFinite(t)) throw TE('Invalid expires');
        line += '; Expires=' + new Date(t).toUTCString();
    }
    if (maxAge !== null && maxAge !== undefined) {
        var m = Math.trunc(+maxAge);
        if (!isFinite(m)) throw TE('Invalid maxAge');
        line += '; Max-Age=' + m;
    }
    line += '; Secure';
    var ss = sameSite === undefined ? 'strict' : String(sameSite);
    if (ss !== 'strict' && ss !== 'lax' && ss !== 'none') throw TE("The provided value '" + ss + "' is not a valid enum value of type CookieSameSite.");
    line += '; SameSite=' + (ss === 'strict' ? 'Strict' : ss === 'lax' ? 'Lax' : 'None');
    if (partitioned) line += '; Partitioned';
    return line;
}
function write(line) {
    WRITE(hereURL(), line);
    check();
}
method(CSP, 'set', 1, isStore, 'CookieStore', function (a, b) {
    checkOrigin();
    var line;
    if (arguments.length >= 2 && !isObj(a)) {
        line = cookieLine(usv(a), usv(b), null, null, null, '/', 'strict', false);
    } else {
        if (!isObj(a)) throw TE("Failed to execute 'set' on 'CookieStore': 2 arguments required.");
        if (a.name === undefined) throw TE("Failed to read the 'name' property from 'CookieInit': Required member is undefined.");
        if (a.value === undefined) throw TE("Failed to read the 'value' property from 'CookieInit': Required member is undefined.");
        var exp = a.expires, ma = a.maxAge;
        if (exp !== undefined && exp !== null && ma !== undefined && ma !== null) throw TE('Cookie expires and maxAge must not both be given');
        line = cookieLine(usv(a.name), usv(a.value), exp, ma, a.domain, a.path, a.sameSite, !!a.partitioned);
    }
    write(line);
    /* (after the change event it may have queued: a task after that one) */
    return new P(function (res) { global.setTimeout(function () { res(undefined); }, 0); });
});
method(CSP, 'delete', 1, isStore, 'CookieStore', function (a) {
    checkOrigin();
    var name, domain = null, path = '/', partitioned = false;
    if (isObj(a)) {
        if (a.name === undefined) throw TE("Failed to read the 'name' property from 'CookieStoreDeleteOptions': Required member is undefined.");
        name = usv(a.name);
        if (a.domain !== undefined) domain = a.domain;
        if (a.path !== undefined) path = a.path;
        partitioned = !!a.partitioned;
    } else {
        if (!arguments.length) throw TE("Failed to execute 'delete' on 'CookieStore': 1 argument required, but only 0 present.");
        name = usv(a);
    }
    name = normalize(name);
    if (BAD.test(name)) throw TE('Cookie name contains an invalid character');
    if (domain !== null) {
        domain = usv(domain).toLowerCase();
        var h = host();
        if (domain[0] === '.') throw TE("Cookie domain must not start with '.'");
        if (h !== domain && !(h.length > domain.length && h.slice(-domain.length - 1) === '.' + domain)) throw TE('Cookie domain must domain-match the current host');
        if (/^__host-/i.test(name)) throw TE('An __Host- cookie must not have a domain');
    }
    path = usv(path === null ? '/' : path);
    if (path && path[0] !== '/') throw TE("Cookie path must start with '/'");
    if (/^__host-/i.test(name) && path && path !== '/') throw TE("An __Host- cookie's path must be '/'");
    var line = (name ? name + '=' : '=') + (path ? '; Path=' + path : '') + (domain !== null ? '; Domain=' + domain : '') +
               '; Expires=Thu, 01 Jan 1970 00:00:01 GMT; Secure; SameSite=Strict' + (partitioned ? '; Partitioned' : '');
    write(line);
    /* (after the change event it may have queued: a task after that one) */
    return new P(function (res) { global.setTimeout(function () { res(undefined); }, 0); });
});
/* (onchange: windows; a worker's store has none) */
if (!KIND) {
    var ONCHANGE = new WeakMap();
    Object.defineProperty(CSP, 'onchange', { enumerable: true, configurable: true,
        get: function onchange() { if (!isStore(this)) throw TE('Illegal invocation'); return ONCHANGE.get(this) || null; },
        set: function onchange(f) {
            if (!isStore(this)) throw TE('Illegal invocation');
            var old = ONCHANGE.get(this);
            if (old && old.__l) this.removeEventListener('change', old.__l);
            if (typeof f === 'function' || isObj(f)) {
                var self = this, l = function (e) { return typeof f === 'function' ? f.call(self, e) : undefined; };
                Object.defineProperty(f, '__l', { value: l, configurable: true });
                ONCHANGE.set(this, f);
                this.addEventListener('change', l);
            } else ONCHANGE.delete(this);
        } });
    var ocd = Object.getOwnPropertyDescriptor(CSP, 'onchange');
    Object.defineProperty(ocd.get, 'name', { value: 'get onchange' });
    Object.defineProperty(ocd.set, 'name', { value: 'set onchange' });
}
function theStore() {
    if (!store) {
        var t = new ET();
        Object.setPrototypeOf(t, CSP);
        REAL.add(t);
        store = t;
    }
    return store;
}
Object.defineProperty(global, '__cyberCookieStore', { configurable: true, get: theStore });
if (!KIND) {
    var etAdd = ET.prototype.addEventListener;
    var csAdd = { addEventListener: function (type) {
        if (isStore(this) && String(type) === 'change') listen();
        return etAdd.apply(this, arguments);
    } }.addEventListener;
    Object.defineProperty(CSP, 'addEventListener', { writable: true, configurable: true, enumerable: false, value: csAdd });
}
/* (window.cookieStore: [SameObject], [SecureContext]) */
if (!KIND) {
    var csGet = { cookieStore: function () { return theStore(); } }.cookieStore;
    Object.defineProperty(csGet, 'name', { value: 'get cookieStore' });
    var WP = global.Window && global.Window.prototype && Object.getOwnPropertyDescriptor(global.Window.prototype, 'document') ? global.Window.prototype : global;
    Object.defineProperty(WP, 'cookieStore', { get: csGet, enumerable: true, configurable: true });
    if (global.__cyberSecureOnly) global.__cyberSecureOnly.push('cookieStore');
    /* (document.cookie writes, dom_api.c, and a fetch's response: what this window sees may have changed) */
    Object.defineProperty(global, '__cyberCookieChanged', { configurable: true, value: function () { if (store) checkSoon(); } });
    var ofetch = global.fetch;
    if (typeof ofetch === 'function') {
        var nf = { fetch: function () {
            var r = ofetch.apply(this, arguments);
            if (store && r && typeof r.then === 'function') r.then(function () { check(); }, function () { check(); });
            return r;
        } }.fetch;
        Object.defineProperty(nf, 'length', { value: ofetch.length });
        Object.defineProperty(global, 'fetch', { value: nf, writable: true, enumerable: true, configurable: true });
    }
}

/* ---- CookieChangeEvent / ExtendableCookieChangeEvent ---- */
function freezeList(l, what) {
    if (l === undefined) return Object.freeze([]);
    if (!isObj(l) || typeof l[Symbol.iterator] !== 'function') throw TE("Failed to read the '" + what + "' property: The provided value cannot be converted to a sequence.");
    var out = [];
    for (var x of l) {
        if (x !== undefined && x !== null && !isObj(x)) throw TE('CookieListItem must be a dictionary');
        var o = {};
        if (x && x.name !== undefined) o.name = usv(x.name);
        if (x && x.value !== undefined) o.value = usv(x.value);
        out.push(o);
    }
    return Object.freeze(out);
}
var EVD = new WeakMap();
function evClass(name, Base) {
    var C = { [name]: function (type, init) {
        if (!new.target) throw TE("Failed to construct '" + name + "': Please use the 'new' operator.");
        if (!arguments.length) throw TE("Failed to construct '" + name + "': 1 argument required, but only 0 present.");
        if (init !== undefined && init !== null && !isObj(init)) throw TE("Failed to construct '" + name + "': The provided value is not of type '" + name + "Init'.");
        var e = Reflect.construct(Base, [type, init], new.target);
        EVD.set(e, { changed: freezeList(init ? init.changed : undefined, 'changed'), deleted: freezeList(init ? init.deleted : undefined, 'deleted') });
        return e;
    } }[name];
    Object.defineProperty(C, 'length', { value: 1 });
    iface(name, C, Base);
    var brand = function (x) { return EVD.has(x); };
    getter(C.prototype, 'changed', brand, function () { return EVD.get(this).changed; });
    getter(C.prototype, 'deleted', brand, function () { return EVD.get(this).deleted; });
    return C;
}
var CookieChangeEvent = !KIND ? evClass('CookieChangeEvent', EV) : null;
if (KIND === 3 && typeof global.ExtendableEvent === 'function') evClass('ExtendableCookieChangeEvent', global.ExtendableEvent);

/* ---- CookieStoreManager: a registration's subscriptions ---- */
var SH = global.__cyberShared || {};
function subsOf(scope) {
    var m = SH.cookieSubs || (SH.cookieSubs = {});
    return m[scope] || (m[scope] = []);
}
var MGR = new WeakMap();
function CookieStoreManager() { throw TE('Illegal constructor'); }
iface('CookieStoreManager', CookieStoreManager);
var MP = CookieStoreManager.prototype;
function isMgr(x) { return MGR.has(x); }
function subList(a, scope) {
    if (!isObj(a) || typeof a[Symbol.iterator] !== 'function') throw TE("Failed to execute: The provided value cannot be converted to a sequence.");
    var out = [];
    for (var s of a) {
        if (s !== undefined && s !== null && !isObj(s)) throw TE('CookieStoreGetOptions must be a dictionary');
        var o = {};
        if (s && s.name !== undefined) o.name = normalize(usv(s.name));
        var u;
        try { u = new URL(s && s.url !== undefined ? usv(s.url) : scope, scope).href; } catch (e) { throw TE('Invalid URL'); }
        if (u.indexOf(scope) !== 0) throw TE('URL must be within the service worker registration scope');
        o.url = u;
        out.push(o);
    }
    return out;
}
method(MP, 'subscribe', 1, isMgr, 'CookieStoreManager', function (a) {
    var scope = MGR.get(this).scope;
    var list = subList(a, scope), cur = subsOf(scope);
    list.forEach(function (s) {
        if (!cur.some(function (c) { return c.name === s.name && c.url === s.url; })) cur.push(s);
    });
    return P.resolve(undefined);
});
method(MP, 'unsubscribe', 1, isMgr, 'CookieStoreManager', function (a) {
    var scope = MGR.get(this).scope;
    var list = subList(a, scope), cur = subsOf(scope);
    list.forEach(function (s) {
        for (var i = cur.length - 1; i >= 0; i--) if (cur[i].name === s.name && cur[i].url === s.url) cur.splice(i, 1);
    });
    return P.resolve(undefined);
});
method(MP, 'getSubscriptions', 0, isMgr, 'CookieStoreManager', function () {
    return P.resolve(subsOf(MGR.get(this).scope).map(function (s) {
        var o = {};
        if (s.name !== undefined) o.name = s.name;
        o.url = s.url;
        return o;
    }));
});
var REG = global.ServiceWorkerRegistration;
if (typeof REG === 'function') {
    var MGRS = new WeakMap();
    var cg = { cookies: function () {
        var m = MGRS.get(this);
        if (!m) {
            m = Object.create(MP);
            MGR.set(m, { scope: String(this.scope) });
            MGRS.set(this, m);
        }
        return m;
    } }.cookies;
    Object.defineProperty(cg, 'name', { value: 'get cookies' });
    Object.defineProperty(REG.prototype, 'cookies', { get: cg, enumerable: true, configurable: true });
}
/* (a service worker's oncookiechange) */
if (KIND === 3) {
    var GSP = global.ServiceWorkerGlobalScope ? global.ServiceWorkerGlobalScope.prototype : Object.getPrototypeOf(global);
    var OCC = Symbol('oncookiechange');
    Object.defineProperty(GSP, 'oncookiechange', { enumerable: true, configurable: true,
        get: function () { return this[OCC] || null; },
        set: function (f) {
            var old = this[OCC];
            if (old && old.__l) this.removeEventListener('cookiechange', old.__l);
            if (typeof f === 'function') {
                var self = this, l = function (e) { return f.call(self, e); };
                Object.defineProperty(f, '__l', { value: l, configurable: true });
                this[OCC] = f;
                this.addEventListener('cookiechange', l);
            } else this[OCC] = null;
        } });
}
})(typeof globalThis !== 'undefined' ? globalThis : this, typeof window !== 'undefined' ? window : undefined);
