/*
 * csp.js - Content Security Policy (CSP Level 3): the policies of a realm
 * (its document's Content-Security-Policy / -Report-Only headers, from
 * __cyberCspHeaders (browser/frame_api.c, a worker's: worker_api.c), its
 * <meta http-equiv> ones, an inherited list for local-scheme documents and
 * workers), the source-list matching of fetches and inline scripts, and
 * violations: SecurityPolicyViolationEvent, fired as a task, and reports to
 * report-uri.  Installed by platform_api_install (fn(global, window)).
 *
 * The engine asks, through globals:
 *   __cyberCspCheck(kind, url, el, flags) -> 0 blocked, 1 allowed, 2 allowed
 *     (redirects to be asked again, flags & 1); kind: script, worker, connect,
 *     img, style, font, media, frame, object, manifest; flags & 2: the element
 *     is parser-inserted.  A blocked element gets its error event here.
 *   __cyberCspInline(el, text, kind) -> may this inline script / style run?
 *   __cyberCsp: the JS API (fetch.js, worker_api.c's Worker constructor).
 */
(function (global, win) {
'use strict';
var WC = global.__cyberWC;
var Ev = global.Event;
if (typeof Ev !== 'function') return;

var WS = /[\t\n\f\r ]+/;
function trimWS(s) { return s.replace(/^[\t\n\f\r ]+|[\t\n\f\r ]+$/g, ''); }

/* ---- parsing (CSP 2.2.1 "parse a serialized CSP") ---- */
function parsePolicy(text, disposition, source, self) {
    var p = { directives: Object.create(null), raw: trimWS(String(text)), disposition: disposition, source: source, self: self };
    String(text).split(';').forEach(function (tok) {
        tok = trimWS(tok);
        if (!tok) return;
        var sp = tok.search(WS);
        var name = (sp < 0 ? tok : tok.slice(0, sp)).toLowerCase();
        if (!/^[a-z0-9-]+$/.test(name)) return;
        if (name in p.directives) return;
        var val = sp < 0 ? [] : trimWS(tok.slice(sp)).split(WS).filter(Boolean);
        /* (a value with a byte outside printable ASCII: the directive is not one, it is ignored) */
        if (val.some(function (v) { return /[^!-~]/.test(v); })) return;
        if (source === 'meta' && (name === 'report-uri' || name === 'frame-ancestors' || name === 'sandbox')) return;
        p.directives[name] = val;
    });
    return p;
}
function parseList(value, disposition, source, self) {
    var out = [];
    String(value).split(',').forEach(function (t) {
        if (trimWS(t)) out.push(parsePolicy(t, disposition, source, self));
    });
    /* (a style directive somewhere: the engine asks about style attributes and sheets, dom_api.c) */
    if (out.some(function (p) { var d = p.directives || {}; return d['style-src'] || d['style-src-attr'] || d['style-src-elem'] || d['default-src']; }))
        Object.defineProperty(global, '__cyberCspStyleOn', { value: true, configurable: true, writable: true });
    /* (upgrade-insecure-requests: the engine upgrades this origin's requests, http_download.c) */
    if (disposition === 'enforce' && out.some(function (p) { return p.directives && p.directives['upgrade-insecure-requests']; })) {
        var o = self || selfOrigin();
        if (o && typeof global.__cyberNoteUIR === 'function') global.__cyberNoteUIR(o);
        uirSelf = true;
    }
    return out;
}
var uirSelf = false;
/* (dom_api.c csp_style_on: the policies read once, whether any has a style directive) */
Object.defineProperty(global, '__cyberCspStyleProbe', { configurable: true, value: function () {
    policies();
    if (global.__cyberCspStyleOn === undefined) Object.defineProperty(global, '__cyberCspStyleOn', { value: false, configurable: true, writable: true });
    return !!global.__cyberCspStyleOn;
} });

/* ---- the realm's policies ---- */
var base = null, metaSeen = typeof WeakSet === 'function' ? new WeakSet() : null, metas = [];
var scanHead = null, scanCount = -1, scanLast = null;     /* (the head as last scanned for metas) */
function selfOrigin() {
    try { var o = global.location.origin; return o && o !== 'null' ? o : null; } catch (e) { return null; }
}
function inheritedFrom() {
    /* (a local-scheme document in a frame: its parent's policies, CSP 4.2.2 / HTML "initialize the document") */
    try {
        var href = String(global.location.href);
        if (!/^(about|blob|data|javascript):/i.test(href)) return null;
        if (!win) return null;
        /* (a frame's: its parent's; a top-level popup's: its opener's, the creator) */
        var src = win.parent !== win ? win.parent : win.opener;
        if (!src || src === win) return null;
        var pc = null;
        try { pc = src.__cyberCsp; } catch (e) { pc = null; }
        if (pc && pc.policies) return pc.policies();
        /* (an opaque origin's, a sandboxed frame's: the parent's list as its realm gives it) */
        if (src === win.parent && typeof global.__cyberParentCsp === 'function') {
            var j = global.__cyberParentCsp();
            if (typeof j === 'string') return JSON.parse(j).map(function (q) { return parsePolicy(q.raw, q.disposition, q.source, q.self); });
        }
        return null;
    } catch (e) { return null; }
}
function basePolicies() {
    if (base) return base;
    base = [];
    var inh = global.__cyberCspInherited;
    if (typeof inh === 'string' && inh) {
        try {
            JSON.parse(inh).forEach(function (q) { base.push(parsePolicy(q.raw, q.disposition, q.source, q.self)); });
        } catch (e) { }
        return base;
    }
    var h = global.__cyberWorkerCspHeaders;
    if (!h) {
        var fromParent = inheritedFrom();
        if (fromParent) { base = fromParent.slice(); return base; }
        try { h = typeof global.__cyberCspHeaders === 'function' ? global.__cyberCspHeaders() : null; } catch (e) { h = null; }
    }
    var self = selfOrigin();
    if (h && h[0]) base = base.concat(parseList(h[0], 'enforce', 'header', self));
    if (h && h[1]) base = base.concat(parseList(h[1], 'report', 'header', self));
    return base;
}
function policies() {
    var b = basePolicies();
    var d = global.document;
    if (d && metaSeen) {
        var head = null;
        try { head = d.head; } catch (e) { }
        var hk = head ? head.childElementCount : -1, hl = head ? head.lastElementChild : null;
        if (head && (head !== scanHead || hk !== scanCount || hl !== scanLast)) {
            scanHead = head; scanCount = hk; scanLast = hl;
            for (var c = head.firstElementChild; c; c = c.nextElementSibling) {
                if (c.localName !== 'meta' || metaSeen.has(c)) continue;
                var he = c.getAttribute('http-equiv');
                if (!he || trimWS(he).toLowerCase() !== 'content-security-policy') continue;
                var content = c.getAttribute('content');
                if (content === null) continue;
                metaSeen.add(c);
                metas = metas.concat(parseList(content, 'enforce', 'meta', selfOrigin()));
            }
        }
    }
    return metas.length ? b.concat(metas) : b;
}

/* ---- Connection-Allowlist (WICG, tentative): an inner list of response-origin and URL patterns the document may
 * connect to; ;redirects=allow asks of each redirect, else (block) a redirect fails ---- */
var calState;
function calParse(v) {
    v = trimWS(String(v || ''));
    var comma = v.indexOf(',');
    if (v[0] !== '(') return null;
    var i = 1, items = [], n = v.length;
    for (;;) {
        while (i < n && v[i] === ' ') i++;
        if (i >= n) return null;
        if (v[i] === ')') { i++; break; }
        if (v[i] === '"') {
            var s = '';
            i++;
            while (i < n && v[i] !== '"') { if (v[i] === '\\') i++; s += v[i++]; }
            if (i >= n) return null;
            i++;
            items.push({ str: s });
        } else {
            var t = '';
            while (i < n && v[i] !== ' ' && v[i] !== ')' && v[i] !== ';') t += v[i++];
            if (!t) return null;
            items.push({ tok: t });
        }
        while (i < n && v[i] === ';') { while (i < n && v[i] !== ' ' && v[i] !== ')') i++; }
    }
    var end = comma > i ? comma : n, rest = v.slice(i, end), red = 'block';
    var m = /;\s*redirects=("?)([a-z]+)\1/.exec(rest);
    if (m && m[2] === 'allow') red = 'allow';
    var pats = [];
    items.forEach(function (it) {
        if (it.tok === 'response-origin') pats.push({ self: true });
        else if (it.str !== undefined && typeof global.URLPattern === 'function') { try { pats.push({ p: new global.URLPattern(it.str) }); } catch (e) { } }
    });
    return { pats: pats, redirects: red };
}
function calGet() {
    if (calState !== undefined) return calState;
    calState = null;
    try {
        var href = String(global.location.href);
        /* (a local-scheme document: its creator's, as a policy container is inherited) */
        if (/^(about|blob|data|javascript):/i.test(href) && win) {
            var src = win.parent !== win ? win.parent : win.opener;
            var pc = null;
            try { pc = src && src !== win ? src.__cyberCsp : null; } catch (e) { pc = null; }
            if (pc && pc.cal) { calState = pc.cal(); return calState; }
        }
        if (win && typeof global.__cyberCalHeader === 'function') calState = calParse(global.__cyberCalHeader());
    } catch (e) { calState = null; }
    return calState;
}
var CAL_SCHEME = { 'http:': 'http:', 'https:': 'https:', 'ws:': 'http:', 'wss:': 'https:' };
function calBlocks(url, redirected) {
    var c = calGet();
    if (!c) return false;
    var u = parseURL(String(url));
    if (!u || !CAL_SCHEME[u.protocol] || exempt[u.href]) return false;
    if (redirected && c.redirects !== 'allow') return true;
    var self = selfOrigin(), uo = CAL_SCHEME[u.protocol] + '//' + u.host;
    for (var i = 0; i < c.pats.length; i++) {
        var p = c.pats[i];
        if (p.self) { if (self && uo === self) return false; }
        else { try { if (p.p.test(u.href)) return false; } catch (e) { } }
    }
    return true;
}

/* ---- source lists (CSP 6.7.2) ---- */
var FALLBACK = {
    'script-src-elem': ['script-src-elem', 'script-src', 'default-src'],
    'script-src-attr': ['script-src-attr', 'script-src', 'default-src'],
    'style-src-elem': ['style-src-elem', 'style-src', 'default-src'],
    'style-src-attr': ['style-src-attr', 'style-src', 'default-src'],
    'worker-src': ['worker-src', 'child-src', 'script-src', 'default-src'],
    'frame-src': ['frame-src', 'child-src', 'default-src'],
    'connect-src': ['connect-src', 'default-src'],
    'img-src': ['img-src', 'default-src'],
    'font-src': ['font-src', 'default-src'],
    'media-src': ['media-src', 'default-src'],
    'object-src': ['object-src', 'default-src'],
    'manifest-src': ['manifest-src', 'default-src']
};
var KIND = { script: 'script-src-elem', worker: 'worker-src', connect: 'connect-src', img: 'img-src', style: 'style-src-elem',
             font: 'font-src', media: 'media-src', frame: 'frame-src', object: 'object-src', manifest: 'manifest-src' };
function directiveOf(p, eff) {
    var l = FALLBACK[eff] || [eff, 'default-src'];
    for (var i = 0; i < l.length; i++) if (p.directives[l[i]]) return { name: l[i], list: p.directives[l[i]] };
    return null;
}
function parseURL(u) { try { return new global.URL(u); } catch (e) { return null; } }
function schemeOf(u) { return u.protocol.slice(0, -1).toLowerCase(); }
function isHTTP(s) { return s === 'http' || s === 'https'; }
var DEFPORT = { http: '80', https: '443', ws: '80', wss: '443', ftp: '21' };
function schemePartMatch(a, b) {
    a = a.toLowerCase(); b = b.toLowerCase();
    return a === b || (a === 'http' && b === 'https') || (a === 'ws' && (b === 'wss' || b === 'http' || b === 'https')) ||
           (a === 'wss' && b === 'https');
}
function hostPartMatch(pat, host) {
    pat = pat.toLowerCase(); host = host.toLowerCase();
    if (pat.charAt(0) === '*') {
        var rest = pat.slice(1);
        return host.length > rest.length && host.slice(-rest.length) === rest;
    }
    return pat === host;
}
function portPartMatch(port, u) {
    var s = schemeOf(u), up = u.port || DEFPORT[s] || '';
    if (port === '') return up === (DEFPORT[s] || '');
    if (port === '*') return true;
    return port === up || (!u.port && port === DEFPORT[s]);
}
function pctDecode(s) { try { return decodeURIComponent(s); } catch (e) { return s; } }
function pathPartMatch(a, b) {
    if (a === '') return true;
    if (a === '/' && b === '') return true;
    var exact = a.charAt(a.length - 1) !== '/';
    var la = a.split('/'), lb = b.split('/');
    if (la.length > lb.length) return false;
    if (exact && la.length !== lb.length) return false;
    if (!exact) la.pop();
    for (var i = 0; i < la.length; i++) if (pctDecode(la[i]) !== pctDecode(lb[i])) return false;
    return true;
}
var HOST_SRC = /^(?:([a-zA-Z][a-zA-Z0-9+.-]*):\/\/)?(\*|(?:\*\.)?[a-zA-Z0-9-]+(?:\.[a-zA-Z0-9-]+)*)(?::(\*|[0-9]+))?(\/[^?#]*)?$/;
function urlMatchesExpr(expr, u, self, redirected) {
    var s = schemeOf(u), lo = expr.toLowerCase();
    var selfU = self ? parseURL(self) : null, selfScheme = selfU ? schemeOf(selfU) : null;
    if (expr === '*') {
        return isHTTP(s) || s === 'ws' || s === 'wss' || (selfScheme !== null && s === selfScheme);
    }
    var m = /^([a-zA-Z][a-zA-Z0-9+.-]*):$/.exec(expr);
    if (m) return schemePartMatch(m[1], s);
    if (lo === "'self'") {
        if (!selfU) return false;
        if (selfU.origin === u.origin) return true;
        var sp = selfU.port || DEFPORT[selfScheme] || '', upp = u.port || DEFPORT[s] || '';
        return selfU.hostname.toLowerCase() === u.hostname.toLowerCase() && sp === upp &&
               (s === 'https' || s === 'wss' || (selfScheme === 'http' && (s === 'http' || s === 'ws')));
    }
    if (expr.charAt(0) === "'") return false;
    m = HOST_SRC.exec(expr);
    if (!m) return false;
    if (!u.hostname) return false;
    if (m[1]) { if (!schemePartMatch(m[1], s)) return false; }
    else if (!(selfScheme && schemePartMatch(selfScheme, s))) return false;
    if (m[2] !== '*' && !hostPartMatch(m[2], u.hostname)) return false;
    if (m[2] === '*' && false) return false;
    if (!portPartMatch(m[3] || '', u)) return false;
    if (m[4] && !redirected && !pathPartMatch(m[4], u.pathname)) return false;
    return true;
}
function listMatchesURL(list, url, self, redirected, ignoreHosts) {
    var u = parseURL(url);
    if (!u) return false;
    if (!list.length) return false;
    for (var i = 0; i < list.length; i++) {
        var e = list[i];
        if (ignoreHosts && e.charAt(0) !== "'" ) continue;
        if (ignoreHosts && e.toLowerCase() === "'self'") continue;
        if (urlMatchesExpr(e, u, self, redirected)) return true;
    }
    return false;
}
function urlHashesOf(list) {
    var out = [];
    for (var i = 0; i < list.length; i++) {
        var e = list[i];
        if (typeof e !== 'string' || e.length < 13 || e.charCodeAt(0) !== 39 || e.slice(1, 12).toLowerCase() !== 'url-sha256-') continue;
        var m = /^'url-sha256-([A-Za-z0-9+/_-]+=*)'$/i.exec(e);
        if (m) out.push(m[1].replace(/-/g, '+').replace(/_/g, '/').replace(/=+$/, ''));
    }
    return out;
}
function has(list, kw) { for (var i = 0; i < list.length; i++) if (list[i].toLowerCase() === kw) return true; return false; }
function nonces(list) {
    var r = [];
    list.forEach(function (e) { var m = /^'nonce-([A-Za-z0-9+/_=-]+)'$/i.exec(e); if (m) r.push(m[1]); });
    return r;
}
function hashes(list) {
    var r = [];
    list.forEach(function (e) {
        var m = /^'(sha256|sha384|sha512)-([A-Za-z0-9+/_=-]+)'$/i.exec(e);
        if (m) r.push({ alg: m[1].toLowerCase(), value: m[2].replace(/-/g, '+').replace(/_/g, '/').replace(/=+$/, '') });
    });
    return r;
}
function utf8(s) {
    var out = [], i, c;
    for (i = 0; i < s.length; i++) {
        c = s.charCodeAt(i);
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < s.length) {
            var d = s.charCodeAt(i + 1);
            if (d >= 0xdc00 && d < 0xe000) { c = 0x10000 + ((c - 0xd800) << 10) + (d - 0xdc00); i++; }
            else c = 0xfffd;
        } else if (c >= 0xd800 && c < 0xe000) c = 0xfffd;
        if (c < 0x80) out.push(c);
        else if (c < 0x800) out.push(0xc0 | (c >> 6), 0x80 | (c & 63));
        else if (c < 0x10000) out.push(0xe0 | (c >> 12), 0x80 | ((c >> 6) & 63), 0x80 | (c & 63));
        else out.push(0xf0 | (c >> 18), 0x80 | ((c >> 12) & 63), 0x80 | ((c >> 6) & 63), 0x80 | (c & 63));
    }
    return new Uint8Array(out);
}
var B64 = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
function b64(u) {
    var s = '', i;
    for (i = 0; i + 2 < u.length; i += 3) { var n = (u[i] << 16) | (u[i + 1] << 8) | u[i + 2]; s += B64[n >> 18] + B64[(n >> 12) & 63] + B64[(n >> 6) & 63] + B64[n & 63]; }
    if (u.length - i === 1) { var a = u[i] << 16; s += B64[a >> 18] + B64[(a >> 12) & 63]; }
    else if (u.length - i === 2) { var b = (u[i] << 16) | (u[i + 1] << 8); s += B64[b >> 18] + B64[(b >> 12) & 63] + B64[(b >> 6) & 63]; }
    return s;
}
var digestCache = Object.create(null);
function digest(alg, text) {
    var key = alg + '\u0000' + text;
    if (key in digestCache) return digestCache[key];
    var r = null;
    try {
        var d = WC && WC.digest({ sha256: 'SHA-256', sha384: 'SHA-384', sha512: 'SHA-512' }[alg], utf8(text));
        if (d) r = b64(new Uint8Array(d));
    } catch (e) { r = null; }
    return (digestCache[key] = r);
}
function hashMatches(list, text) {
    var hs = hashes(list);
    for (var i = 0; i < hs.length; i++) if (digest(hs[i].alg, text) === hs[i].value) return true;
    return false;
}
/* (an element's nonce, if it is nonceable: CSP 6.7.3.1 "is element nonceable") */
function nonceOf(el) {
    if (!el || typeof el !== 'object') return '';
    var n = '';
    try { n = el.nonce; } catch (e) { }
    if (typeof n !== 'string' || !n) { try { n = el.getAttribute('nonce') || ''; } catch (e) { n = ''; } }
    if (!n) return '';
    try {
        var at = el.attributes;
        for (var i = 0; i < at.length; i++) {
            var nm = at[i].name.toLowerCase(), v = String(at[i].value).toLowerCase();
            if (nm.indexOf('<script') >= 0 || nm.indexOf('<style') >= 0 || v.indexOf('<script') >= 0 || v.indexOf('<style') >= 0) return '';
        }
    } catch (e) { }
    return n;
}
function integrityMatches(list, el) {
    var integ = '';
    try { integ = el && el.getAttribute ? el.getAttribute('integrity') || '' : ''; } catch (e) { }
    if (!integ) return false;
    var hs = hashes(list);
    if (!hs.length) return false;
    var meta = trimWS(integ).split(WS).map(function (t) {
        var m = /^(sha256|sha384|sha512)-([A-Za-z0-9+/=_-]+)/i.exec(t);
        return m ? { alg: m[1].toLowerCase(), value: m[2].replace(/-/g, '+').replace(/_/g, '/').replace(/=+$/, '') } : null;
    });
    if (meta.some(function (m) { return !m; })) return false;
    return meta.length > 0 && meta.every(function (m) { return hs.some(function (h) { return h.alg === m.alg && h.value === m.value; }); });
}

/* ---- violations (CSP 5.3, 5.5) ---- */
var SPV_STATE = new WeakMap();
var DISPOSITIONS = ['enforce', 'report'];
function str(v, d) { return v === undefined ? d : String(v); }
function SecurityPolicyViolationEvent(type, init) {
    if (!new.target) throw new TypeError("Failed to construct 'SecurityPolicyViolationEvent': Please use the 'new' operator");
    if (arguments.length < 1) throw new TypeError("Failed to construct 'SecurityPolicyViolationEvent': 1 argument required, but only 0 present.");
    if (init !== undefined && init !== null && typeof init !== 'object' && typeof init !== 'function')
        throw new TypeError("Failed to construct 'SecurityPolicyViolationEvent': The provided value is not of type 'SecurityPolicyViolationEventInit'.");
    var i = init || {};
    var st = {
        documentURI: str(i.documentURI, ''), referrer: str(i.referrer, ''), blockedURI: str(i.blockedURI, ''),
        violatedDirective: str(i.violatedDirective, ''), effectiveDirective: str(i.effectiveDirective, ''),
        originalPolicy: str(i.originalPolicy, ''), sourceFile: str(i.sourceFile, ''), sample: str(i.sample, ''),
        disposition: str(i.disposition, 'enforce'), statusCode: i.statusCode === undefined ? 0 : (Number(i.statusCode) & 0xffff) >>> 0,
        lineNumber: i.lineNumber === undefined ? 0 : Number(i.lineNumber) >>> 0, columnNumber: i.columnNumber === undefined ? 0 : Number(i.columnNumber) >>> 0
    };
    if (DISPOSITIONS.indexOf(st.disposition) < 0)
        throw new TypeError("Failed to construct 'SecurityPolicyViolationEvent': The provided value '" + st.disposition + "' is not a valid enum value of type SecurityPolicyViolationEventDisposition.");
    var e = Reflect.construct(Ev, [type, init], new.target);
    if (Object.getPrototypeOf(e) !== new.target.prototype) Object.setPrototypeOf(e, new.target.prototype);
    SPV_STATE.set(e, st);
    return e;
}
SecurityPolicyViolationEvent.prototype = Object.create(Ev.prototype, { constructor: { value: SecurityPolicyViolationEvent, writable: true, configurable: true } });
Object.setPrototypeOf(SecurityPolicyViolationEvent, Ev);
['documentURI', 'referrer', 'blockedURI', 'effectiveDirective', 'violatedDirective', 'originalPolicy', 'sourceFile', 'sample',
 'disposition', 'statusCode', 'lineNumber', 'columnNumber'].forEach(function (k) {
    var g = function () { var s = SPV_STATE.get(this); if (!s) throw new TypeError('Illegal invocation'); return s[k]; };
    Object.defineProperty(g, 'name', { value: 'get ' + k });
    Object.defineProperty(SecurityPolicyViolationEvent.prototype, k, { get: g, enumerable: true, configurable: true });
});
Object.defineProperty(SecurityPolicyViolationEvent.prototype, Symbol.toStringTag, { value: 'SecurityPolicyViolationEvent', configurable: true });
Object.defineProperty(global, 'SecurityPolicyViolationEvent', { value: SecurityPolicyViolationEvent, writable: true, configurable: true });

function stripForReport(url) {
    var u = parseURL(url);
    if (!u) return String(url);
    var s = schemeOf(u);
    if (!isHTTP(s) && s !== 'ws' && s !== 'wss') return s;
    u.hash = ''; u.username = ''; u.password = '';
    return u.href;
}
/* (a violation's source file: stripped, its query too, as browsers report it; not a URL, nothing) */
function stripSource(f) {
    if (!parseURL(f)) return '';
    var s = stripForReport(f);
    var u = parseURL(s);
    if (u && isHTTP(schemeOf(u))) { u.search = ''; s = u.href; }
    return s;
}
/* (where the violation came from: the first script frame of the stack with a URL) */
function sourceLoc() {
    var st = '';
    try { st = String(new Error().stack || ''); } catch (e) { }
    var lines = st.split('\n');
    for (var i = 0; i < lines.length; i++) {
        var m = /([a-zA-Z][a-zA-Z0-9+.\-]*:(?!\d)[^\s()]*?):(\d+)(?::(\d+))?\)?\s*$/.exec(lines[i]);
        if (m) return { file: m[1], line: +m[2], col: m[3] ? +m[3] : 0 };
        /* (a URL with parentheses in it, a pipe=header(...) query: the frame's location is what follows "at name (") */
        var t = lines[i].replace(/^\s*at\s+/, ''), op = t.indexOf(' (');
        if (op >= 0 && /\)\s*$/.test(t)) t = t.slice(op + 2).replace(/\)\s*$/, '');
        var m2 = /^([a-zA-Z][a-zA-Z0-9+.\-]*:(?!\d)\S*?):(\d+)(?::(\d+))?$/.exec(t.trim());
        if (m2) return { file: m2[1], line: +m2[2], col: m2[3] ? +m2[3] : 0 };
    }
    return null;
}
function docURL() { try { return String(global.location.href); } catch (e) { return ''; } }
var reported = [];
function violate(p, eff, blocked, el, sample, loc) {
    /* (a WebSocket's URL as its fetch's: http(s), WebSockets "establish a WebSocket connection") */
    if (typeof blocked === 'string' && /^wss?:/i.test(blocked)) blocked = (/^wss:/i.test(blocked) ? 'https:' : 'http:') + blocked.replace(/^wss?:/i, '');
    /* (the console's note of it, as browsers print one) */
    try { if (global.console && global.console.warn) global.console.warn((p.disposition === 'report' ? '[Report Only] ' : '') + "Refused to load " + blocked + " because it violates the Content Security Policy directive '" + eff + "'"); } catch (e) { }
    var d = global.document;
    var docu = stripForReport(docURL());
    var ref = '';
    try { ref = d ? String(d.referrer) : ''; } catch (e) { }
    var l = loc || sourceLoc();
    var st = 200;
    try { if (!isHTTP(String(global.location.protocol).slice(0, -1))) st = 0; } catch (e) { }
    var init = {
        documentURI: docu, referrer: ref, blockedURI: blocked, violatedDirective: eff, effectiveDirective: eff,
        originalPolicy: p.raw, sourceFile: l ? stripSource(l.file) : '', sample: sample || '',
        disposition: p.disposition === 'report' ? 'report' : 'enforce', statusCode: st,
        lineNumber: l ? l.line : 0, columnNumber: l ? l.col : 0, bubbles: true, composed: true
    };
    global.setTimeout(function () {
        var target = el && el.isConnected ? el : (d || global);
        var ev = new SecurityPolicyViolationEvent('securitypolicyviolation', init);
        try {
            if (global.__cyberDispatchTrusted) global.__cyberDispatchTrusted(target, ev); else target.dispatchEvent(ev);
        } catch (e) { }
    }, 0);
    /* (and a report for ReportingObservers, Reporting 3: csp-violation, reporting.js) */
    if (typeof global.__cyberQueueReport === 'function') {
        try { global.__cyberQueueReport('csp-violation', { documentURL: init.documentURI, referrer: init.referrer, blockedURL: init.blockedURI, effectiveDirective: eff,
            originalPolicy: p.raw, sourceFile: init.sourceFile || null, sample: init.sample, disposition: init.disposition, statusCode: init.statusCode,
            lineNumber: init.lineNumber || null, columnNumber: init.columnNumber || null }, docu, reportGroup(p)); } catch (e) { }
    }
    sendReport(p, init);
}
/* (a policy's report-to group: its first token) */
function reportGroup(p) {
    var l = p && p.directives && p.directives['report-to'];
    return l && l.length ? String(l[0]) : null;
}
/* (CSP 'report-sha256' and the like, csp-hash reports: the algorithms some policy's script-src (or default-src) asks for,
 * with a report-to group; a script fetched under them: its digest to each group, its hash empty when its response is
 * opaque (cross-origin, no CORS); never to ReportingObservers) */
function hashPolicies() {
    var out = [];
    policies().forEach(function (p) {
        var g = reportGroup(p);
        if (!g) return;
        var d = p.directives['script-src-elem'] || p.directives['script-src'] || p.directives['default-src'];
        if (!d) return;
        (d.list || d).forEach(function (e) {
            var m = /^'report-(sha256|sha384|sha512)'$/i.exec(e);
            if (m) out.push({ alg: m[1].toLowerCase(), group: g });
        });
    });
    return out;
}
hide('__cyberCspHashAlgs', function () {
    var a = [];
    hashPolicies().forEach(function (h) { if (a.indexOf(h.alg) < 0) a.push(h.alg); });
    return a.join(' ');
});
hide('__cyberCspHashReport', function (url, el, digests) {
    if (typeof global.__cyberReportEndpoint !== 'function') return;
    var hp = hashPolicies();
    if (!hp.length) return;
    var opaque = false;
    try {
        var u = new global.URL(String(url), docURL());
        opaque = u.origin !== global.location.origin && !(el && el.getAttribute && el.getAttribute('crossorigin') !== null);
    } catch (e) { }
    hp.forEach(function (h) {
        var dg = digests && digests[h.alg];
        global.__cyberReportEndpoint(h.group, 'csp-hash', docURL(), {
            documentURL: docURL(), subresourceURL: String(url), hash: opaque || !dg ? '' : h.alg + '-' + dg,
            type: 'subresource', destination: 'script' });
    });
});
/* (WebAssembly compiled: script-src's (or default-src's) 'unsafe-eval' or 'wasm-unsafe-eval', CSP 4.4
 * EnsureCSPDoesNotBlockWasmByteCompilation; a violation of "wasm-eval" otherwise) */
hide('__cyberCspWasm', function () {
    if (trustedDepth) return true;
    var ps = policies();
    if (!ps.length) return true;
    var allowed = true;
    for (var i = 0; i < ps.length; i++) {
        var p = ps[i], d = directiveOf(p, 'script-src');
        if (!d) continue;
        if (has(d.list, "'unsafe-eval'") || has(d.list, "'wasm-unsafe-eval'")) continue;
        violate(p, 'script-src', 'wasm-eval', null, '', null);
        if (p.disposition !== 'report') allowed = false;
    }
    return allowed;
});
function sendReport(p, init) {
    var uris = p.directives['report-uri'];
    if (!uris || !uris.length || typeof global.fetch !== 'function') return;
    var body = JSON.stringify({ 'csp-report': {
        'document-uri': init.documentURI, 'referrer': init.referrer, 'violated-directive': init.violatedDirective,
        'effective-directive': init.effectiveDirective, 'original-policy': init.originalPolicy, 'disposition': init.disposition,
        'blocked-uri': init.blockedURI, 'line-number': init.lineNumber, 'column-number': init.columnNumber,
        'source-file': init.sourceFile, 'status-code': init.statusCode, 'script-sample': init.sample } });
    uris.forEach(function (u) {
        var abs;
        try { abs = new global.URL(u, docURL()).href; } catch (e) { return; }
        try {
            inReport++;
            global.fetch(abs, { method: 'POST', body: body, headers: { 'Content-Type': 'application/csp-report' }, credentials: 'same-origin', keepalive: true })
                .catch(function () { });
        } catch (e) { } finally { inReport--; }
    });
}
var inReport = 0, exempt = Object.create(null);

/* ---- the checks ---- */
/* (the nonce of the script that ran last: an import() it makes, or code it hands setTimeout or eval, fetches with it,
 * HTML "fetch options" of the active script) */
var lastNonce = '';
/* (reportURL: what a violation names, the request's first URL after a redirect: CSP 5.4 "request's URL") */
function allowFetch(kind, url, el, flags, reportURL) {
    var ps = policies();
    if (!ps.length) return 1;
    if (kind === 'script' && el) lastNonce = nonceOf(el);
    var eff = KIND[kind] || kind;
    var redirected = !!(flags & 1), parser = !!(flags & 2);
    var blocked = false, any = false;
    /* (a prefetch: allowed when any fetch directive of a policy allows its URL; CSP "prefetch" requests) */
    if (kind === 'prefetch') {
        var FD = ['child-src', 'connect-src', 'default-src', 'font-src', 'frame-src', 'img-src', 'manifest-src', 'media-src', 'object-src',
                  'script-src', 'script-src-elem', 'style-src', 'style-src-elem', 'worker-src'];
        for (var pi = 0; pi < ps.length; pi++) {
            var pp = ps[pi], have = false, okp = false;
            for (var fi = 0; fi < FD.length && !okp; fi++) {
                var lst = pp.directives[FD[fi]];
                if (!lst) continue;
                have = true;
                if (listMatchesURL(lst, url, pp.self, redirected)) okp = true;
            }
            if (!have) continue;
            any = true;
            if (!okp) {
                violate(pp, 'default-src', stripForReport(url), el, '', null);
                if (pp.disposition !== 'report') blocked = true;
            }
        }
        return blocked ? 0 : any ? 2 : 1;
    }
    for (var i = 0; i < ps.length; i++) {
        var p = ps[i], d = directiveOf(p, eff);
        if (!d) continue;
        any = true;
        var ok;
        if (eff === 'script-src-elem') {
            var nc = el ? nonceOf(el) : lastNonce;
            if (nc && nonces(d.list).indexOf(nc) >= 0) ok = true;
            else if (integrityMatches(d.list, el)) ok = true;
            else if (has(d.list, "'strict-dynamic'")) ok = !parser;
            else if (has(d.list, "'strict-dynamic-url'") && !parser) ok = true;
            else if (urlHashesOf(d.list).length) {
                /* (url-sha256- sources (CSP URL hashes, tentative): the URL's digest, or its src attribute's as written (a
                 * relative URL); with one, host and scheme sources don't count) */
                var uh = urlHashesOf(d.list), ud = digest('sha256', String(url));
                var rawSrc = null;
                try { rawSrc = el && el.getAttribute ? el.getAttribute('src') : null; } catch (e) { }
                var rd = rawSrc !== null && rawSrc !== String(url) ? digest('sha256', rawSrc) : null;
                ok = !!(ud && uh.indexOf(ud.replace(/=+$/, '')) >= 0) || !!(rd && uh.indexOf(rd.replace(/=+$/, '')) >= 0) || listMatchesURL(d.list, url, p.self, redirected, true);
            } else ok = listMatchesURL(d.list, url, p.self, redirected);
        } else if (eff === 'worker-src' && has(d.list, "'strict-dynamic'") && /^(script-src|default-src)$/.test(d.name)) ok = true;
        else ok = listMatchesURL(d.list, url, p.self, redirected);
        if (!ok) {
            violate(p, eff, stripForReport(reportURL || url), el, '', null);
            if (p.disposition !== 'report') blocked = true;
        }
    }
    if (blocked) return 0;
    return any ? 2 : 1;
}
function allowInline(el, text, kind) {
    var ps = policies();
    if (!ps.length) return true;
    if (/^script/.test(kind) && kind !== 'script-attr' && kind !== 'script-nav' && el) lastNonce = nonceOf(el);
    var parserInserted = kind === 'script-parser';
    if (parserInserted) kind = 'script';
    /* (script-nav: a javascript: URL navigated to, CSP 4.2.4: script-src-elem's, its hash only with 'unsafe-hashes', no nonce) */
    var nav = kind === 'script-nav';
    var eff = kind === 'style' ? 'style-src-elem' : kind === 'style-attr' ? 'style-src-attr' : kind === 'script-attr' ? 'script-src-attr' : 'script-src-elem';
    var isAttr = /-attr$/.test(eff) || nav;
    var allowed = true;
    text = String(text);
    for (var i = 0; i < ps.length; i++) {
        var p = ps[i], d = directiveOf(p, eff);
        if (!d) continue;
        var list = d.list, ok = false;
        var hasNH = list.some(function (e) { return /^'(nonce-|sha256-|sha384-|sha512-)/i.test(e); });
        var sd = /^script/.test(eff) && has(list, "'strict-dynamic'");
        if (has(list, "'unsafe-inline'") && !hasNH && !sd) ok = true;
        /* (a script the page inserted, under 'strict-dynamic': allowed, as its fetches are) */
        if (!ok && sd && !isAttr && !parserInserted) ok = true;
        if (!ok && !isAttr) { var nc = nonceOf(el); if (nc && nonces(list).indexOf(nc) >= 0) ok = true; }
        if (!ok && (!isAttr || has(list, "'unsafe-hashes'")) && hashMatches(list, text)) ok = true;
        if (!ok) {
            var sample = has(list, "'report-sample'") ? text.slice(0, 40) : '';
            violate(p, eff, 'inline', el, sample, null);
            if (p.disposition !== 'report') allowed = false;
        }
    }
    return allowed;
}
/* (eval and new Function: script-src's 'unsafe-eval', CSP 4.4 EnsureCSPDoesNotBlockStringCompilation) */
function allowEval(source) {
    var ps = policies();
    if (!ps.length) return true;
    var allowed = true;
    for (var i = 0; i < ps.length; i++) {
        var p = ps[i], d = directiveOf(p, 'script-src');
        if (!d) continue;
        if (has(d.list, "'unsafe-eval'") || has(d.list, "'trusted-types-eval'")) continue;
        violate(p, 'script-src', 'eval', null, has(d.list, "'report-sample'") ? String(source).slice(0, 40) : '', null);
        if (p.disposition !== 'report') allowed = false;
    }
    return allowed;
}
function errorLater(el) {
    if (!el || typeof el.dispatchEvent !== 'function') return;
    global.setTimeout(function () {
        var e = new Ev('error');
        try { if (global.__cyberDispatchTrusted) global.__cyberDispatchTrusted(el, e); else el.dispatchEvent(e); } catch (x) { }
    }, 0);
}

/* (the parser's elements: their nonces hidden before each of its scripts and once it is done, reflect.js) */
function headerDelivered() {
    var ps = basePolicies();
    for (var i = 0; i < ps.length; i++) if (ps[i].source === 'header') return true;
    return false;
}
function hideNonces() {
    var d = global.document, hide = global.__cyberNonceHide;
    if (!d || typeof hide !== 'function' || !headerDelivered()) return;
    var list;
    try { list = d.querySelectorAll('[nonce]:not([nonce=""])'); } catch (e) { return; }
    for (var i = 0; i < list.length; i++) hide(list[i]);
}
var prevBefore = global.__cyberBeforeParserScript;
global.__cyberBeforeParserScript = function () {
    if (global.document) hideNonces();
    return typeof prevBefore === 'function' ? prevBefore.apply(this, arguments) : undefined;
};
if (typeof global.addEventListener === 'function') global.addEventListener('DOMContentLoaded', function () { hideNonces(); }, true);

var api = {
    /* (upgrade-insecure-requests in an enforced policy of this realm's) */
    /* (an inherited policy's too: a local document's, its parent's) */
    uir: function () { return uirSelf || global.__cyberCreatorUIR === true || policies().some(function (p) { return p.disposition !== 'report' && p.directives && p.directives['upgrade-insecure-requests']; }); },
    policies: policies,
    allow: function (kind, url, el, flags, reportURL) { return allowFetch(kind, url, el || null, flags | 0, reportURL) !== 0; },
    allowInline: allowInline,
    allowEval: allowEval,
    serialize: function () {
        return JSON.stringify(policies().map(function (p) { return { raw: p.raw, disposition: p.disposition, source: p.source, self: p.self }; }));
    },
    /* (a URL no policy is asked about: the conformance harness's result endpoint, tests/conformance/wpt_server.js) */
    exemptURL: function (u) { exempt[String(u)] = true; },
    cal: calGet,
    calBlocks: calBlocks,
    exempted: function (u) { return !!exempt[String(u)]; },
    reporting: function (url) {
        if (inReport > 0 || exempt[url]) return true;
        var ps = policies();
        for (var i = 0; i < ps.length; i++) {
            var r = ps[i].directives['report-uri'];
            if (!r) continue;
            for (var j = 0; j < r.length; j++) { try { if (new global.URL(r[j], docURL()).href === url) return true; } catch (e) { } }
        }
        return false;
    },
    errorLater: errorLater,
    /* (another check's violation: trusted_types.js) */
    violate: function (p, eff, blocked, el, sample) { violate(p, eff, blocked, el || null, sample); }
};
function hide(name, v) { Object.defineProperty(global, name, { value: v, writable: true, configurable: true, enumerable: false }); }
hide('__cyberCsp', api);
hide('__cyberCspCheck', function (kind, url, el, flags) {
    /* (a module worker's graph being fetched: its creator's policy, worker_api.c) */
    if (typeof global.__cyberCspOuter === 'function' && kind === 'script') return global.__cyberCspOuter(String(url), flags | 0);
    /* ("cal": the Connection-Allowlist alone, for what no CSP directive here is asked about) */
    var r = calBlocks(url, !!(flags & 1)) ? 0 : kind === 'cal' ? 1 : allowFetch(String(kind), String(url), el && typeof el === 'object' ? el : null, flags | 0);
    if (r === 0 && el && typeof el === 'object' && !(flags & 1)) errorLater(el);
    return r;
});
/* (img-src for an <img>, image_api.c: el null, -1 when a policy could say no, 1 when none can; else asked once per element
 * and URL, fresh (a src set) asking again; a no reported, and the element's error event queued) */
var imgSeen = typeof WeakMap === 'function' ? new WeakMap() : null;
hide('__cyberCspImg', function (url, el, fresh) {
    var ps = policies(), cl = calGet();
    if (!ps.length && !cl) return 1;
    if (!el || typeof el !== 'object') {
        if (cl) return -1;
        for (var i = 0; i < ps.length; i++) if (ps[i].directives['img-src'] || ps[i].directives['default-src']) return -1;
        return 1;
    }
    url = String(url);
    var m = imgSeen ? imgSeen.get(el) : null;
    if (m && m.url === url && !fresh) return m.r;
    var r = calBlocks(url, false) ? 0 : allowFetch('img', url, el, 0);
    if (r === 0) errorLater(el);
    if (imgSeen) imgSeen.set(el, { url: url, r: r });
    return r;
});
hide('__cyberCspInline', function (el, text, kind) { return allowInline(el, text, kind ? String(kind) : 'script'); });
var trustedDepth = 0;
/* (string compilation the engine's own: an inline handler (its own check), wasm's code, a layout worklet) */
hide('__cyberTrustedEval', function (src) { trustedDepth++; try { return (0, eval)(src); } finally { trustedDepth--; } });
hide('__cyberTrusted', function (f) { trustedDepth++; try { return f(); } finally { trustedDepth--; } });
hide('__cyberFunction', function () { trustedDepth++; try { return Function.apply(null, arguments); } finally { trustedDepth--; } });
var ttTimerDepth = 0;
/* (a timer's code: Trusted Types checked when it was set, trusted_types.js __cyberTTTimer) */
hide('__cyberTTTimerRun', function (c) { ttTimerDepth++; try { return (0, eval)(c); } finally { ttTimerDepth--; } });
hide('__cyberCspEval', function (src, trusted, fn) {
    if (trustedDepth) return true;
    if (ttTimerDepth) trusted = true;
    /* (Trusted Types: a string not from TrustedScripts only, under require-trusted-types-for, the default policy's to pass) */
    if (!trusted && typeof global.__cyberTTCompliant === 'function' && global.__cyberTrustedTypes && global.__cyberTrustedTypes.required()) {
        var ok, s_ = String(src);
        /* (a Function constructor's: its source from the parameters on, as Trusted Types builds it) */
        if (fn) s_ = s_.replace(/^\((?:async\s+)?function\s*\*?\s*anonymous\(/, '(');
        try { ok = global.__cyberTTCompliant('TrustedScript', s_, fn ? 'Function' : 'eval', null) === s_; } catch (e) { ok = false; }
        if (!ok) throw new EvalError("Refused to evaluate a string as JavaScript because this document requires 'TrustedScript' assignment.");
    }
    if (allowEval(src)) return true;
    throw new EvalError("Refused to evaluate a string as JavaScript because 'unsafe-eval' is not an allowed source of script in the Content Security Policy.");
});
})
