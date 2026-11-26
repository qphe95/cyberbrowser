/*
 * permissions_policy.js - Permissions Policy (https://w3c.github.io/webappsec-permissions-policy/): a document's policy
 * from its Permissions-Policy header (__cyberPPHeader, frame_api.c) and, in a frame, what its container allows
 * (allow, allowfullscreen) of its parent's; document.permissionsPolicy (and featurePolicy) and an iframe's
 * permissionsPolicy, the policy its next document would get.  Installed by platform_api_install, fn(global, window).
 */
(function (global, win) {
'use strict';
if (!win || typeof global.Document !== 'function') return;
var D = global.Document.prototype;
var existing = Object.getOwnPropertyDescriptor(D, 'permissionsPolicy');
if (existing && existing.get && existing.get.__cyberPP) return;
/* (the features, and those whose default allowlist is * rather than 'self') */
var FEATURES = ['accelerometer', 'ambient-light-sensor', 'attribution-reporting', 'autoplay', 'bluetooth', 'browsing-topics', 'camera',
    'captured-surface-control', 'compute-pressure', 'cross-origin-isolated', 'deferred-fetch', 'digital-credentials-create', 'keyboard-map', 'digital-credentials-get', 'display-capture',
    'encrypted-media', 'fullscreen', 'gamepad', 'geolocation', 'gyroscope', 'hid', 'identity-credentials-get', 'idle-detection',
    'language-detector', 'local-fonts', 'magnetometer', 'microphone', 'midi', 'otp-credentials', 'payment', 'picture-in-picture',
    'publickey-credentials-create', 'publickey-credentials-get', 'rewriter', 'screen-wake-lock', 'serial', 'speaker-selection',
    'storage-access', 'summarizer', 'translator', 'usb', 'web-share', 'window-management', 'writer', 'xr-spatial-tracking',
    'clipboard-read', 'clipboard-write', 'sync-xhr', 'document-domain', 'execution-while-not-rendered', 'execution-while-out-of-viewport',
    'unload', 'focus-without-user-activation', 'private-state-token-issuance', 'private-state-token-redemption'];
var STAR = { 'attribution-reporting': 1, 'browsing-topics': 1, 'gamepad': 1, 'picture-in-picture': 1, 'storage-access': 1, 'sync-xhr': 1,
             'document-domain': 1, 'execution-while-not-rendered': 1, 'execution-while-out-of-viewport': 1, 'unload': 1,
             'focus-without-user-activation': 1 };
function originOf(u) {
    try {
        var x = new global.URL(String(u));
        if (x.protocol === 'data:' || x.protocol === 'javascript:') return 'null';
        return x.origin;
    } catch (e) { return 'null'; }
}
/* (a Permissions-Policy header, a structured-field dictionary: feature -> { all, self, origins }) */
function parseHeader(v) {
    var out = {};
    if (!v) return out;
    var s = String(v), i = 0, n = s.length;
    var ws = function () { while (i < n && (s[i] === ' ' || s[i] === '\t')) i++; };
    var token = function () { var b = i; while (i < n && /[A-Za-z0-9*_\-.:%/]/.test(s[i])) i++; return s.slice(b, i); };
    var item = function () {
        ws();
        if (s[i] === '"') { i++; var b = i; while (i < n && s[i] !== '"') { if (s[i] === '\\') i++; i++; } var str = s.slice(b, i); i++; return { str: str }; }
        var t = token();
        return t ? { tok: t } : null;
    };
    var params = function () { while (i < n && s[i] === ';') { i++; token(); if (s[i] === '=') { i++; item(); } } };
    while (i < n) {
        ws();
        var key = token().toLowerCase();
        if (!key) { while (i < n && s[i] !== ',') i++; i++; continue; }
        var entry = { all: false, self: false, origins: [] }, bad = false;
        if (s[i] === '=') {
            i++;
            ws();
            var add = function (it) {
                if (!it) { bad = true; return; }
                if (it.tok === '*') entry.all = true;
                else if (it.tok === 'self') entry.self = true;
                else if (it.str !== undefined) { var o = originOf(it.str); if (o !== 'null') entry.origins.push(o); }
                else if (it.tok !== undefined) bad = true;
            };
            if (s[i] === '(') {
                i++;
                for (;;) { ws(); if (i >= n) { bad = true; break; } if (s[i] === ')') { i++; break; } add(item()); params(); }
            } else add(item());
        } else entry.self = true;      /* (a bare key: true, the "self" of a boolean) */
        params();
        ws();
        if (i < n && s[i] !== ',') { bad = true; while (i < n && s[i] !== ',') i++; }
        i++;
        if (!bad && !(key in out)) out[key] = entry;
    }
    return out;
}
/* (an allow attribute: feature -> allowlist, 'src' the frame's own origin) */
function parseAllow(v, srcOrigin, selfOrigin) {
    var out = {};
    if (!v) return out;
    String(v).split(';').forEach(function (d) {
        var t = d.trim().split(/[\t\n\f\r ]+/).filter(Boolean);
        if (!t.length) return;
        var f = t[0].toLowerCase();
        if (f in out) return;
        var e = { all: false, origins: [] };
        var vals = t.slice(1);
        if (!vals.length) vals = ["'src'"];
        vals.forEach(function (x) {
            var l = x.toLowerCase();
            if (x === '*') e.all = true;
            else if (l === "'self'") e.origins.push(selfOrigin);
            else if (l === "'src'") e.origins.push(srcOrigin);
            else if (l === "'none'") { }
            else { var o = originOf(x); if (o !== 'null') e.origins.push(o); }
        });
        out[f] = e;
    });
    return out;
}
function matches(e, origin, selfOrigin) {
    if (!e) return false;
    if (e.all) return true;
    if (e.self && origin === selfOrigin) return true;
    return e.origins.indexOf(origin) >= 0;
}
/* (the policy a document of origin `origin` gets in container `frame` of the parent document's policy, or top level) */
function computePolicy(parent, frame, origin, header) {
    var pol = { origin: origin, inherited: {}, declared: parseHeader(header) };
    FEATURES.forEach(function (f) {
        var ok = true;
        if (parent) {
            /* (the parent's own: enabled for its origin; and the container's allowlist for this origin) */
            if (!parent.enabled(f, parent.origin)) ok = false;
            else {
                var cont = frame ? frame.allow : {};
                if (f === 'fullscreen' && frame && frame.allowfullscreen && !cont[f]) cont = Object.assign({}, cont, { fullscreen: { all: true, origins: [] } });
                /* (and "is feature enabled in document for origin": the parent's header allowlist, if it declares one, the
                 * child's origin in it; undeclared, enabled) */
                if (cont[f]) ok = matches(cont[f], origin, parent.origin) && (parent.declared[f] ? matches(parent.declared[f], origin, parent.origin) : true);
                else if (STAR[f]) ok = parent.enabled(f, origin) || parent.enabled(f, parent.origin);
                else ok = origin === parent.origin && origin !== 'null';
            }
            if (frame && frame.sandboxed && origin === 'null' && !STAR[f] && !(frame.allow[f] && frame.allow[f].all)) ok = ok && false;
        }
        pol.inherited[f] = ok;
    });
    pol.enabled = function (f, o) {
        if (!pol.inherited[f]) return false;
        var d = pol.declared[f];
        if (d) return matches(d, o, pol.origin);
        if (STAR[f]) return true;
        return o === pol.origin;
    };
    pol.allowlist = function (f) {
        if (FEATURES.indexOf(f) < 0 || !pol.inherited[f]) return [];
        var d = pol.declared[f];
        if (d) {
            if (d.all) return ['*'];
            var l = d.origins.slice();
            if (d.self && l.indexOf(pol.origin) < 0) l.unshift(pol.origin);
            return l;
        }
        return STAR[f] ? ['*'] : [pol.origin];
    };
    return pol;
}
var DOC_POLICY = new WeakMap();
function documentPolicy(doc) {
    var p = DOC_POLICY.get(doc);
    if (p) return p;
    var w = doc.defaultView, origin = originOf(doc.URL);
    try { if (w && w.origin) origin = w.origin; } catch (e) { }
    var parent = null, frame = null;
    try {
        var fe = w && w.frameElement;
        if (fe && fe.ownerDocument) {
            /* (the parent's policy as its own realm has it: its header is its realm's to read) */
            var pw = fe.ownerDocument.defaultView;
            parent = pw && pw !== global && typeof pw.__cyberPPDoc === 'function' ? pw.__cyberPPDoc(fe.ownerDocument) : documentPolicy(fe.ownerDocument);
            frame = containerOf(fe, origin);
        }
        else if (w && w.parent && w.parent !== w) {
            /* (a cross-origin parent: its policy isn't ours to see, the default 'self' rules for its origin; our frame
             * element's allow attribute from the frame tree) */
            var po = 'opaque-parent';
            if (w === global && typeof global.__cyberAncestorOrigins === 'function') { try { po = global.__cyberAncestorOrigins()[0] || po; } catch (e) { } }
            parent = computePolicy(null, null, po, '');
            /* (the parent's policy as its realm has it, header and all, when the frame tree gives it) */
            var pj = null;
            if (w === global && typeof global.__cyberParentPolicy === 'function') { try { pj = JSON.parse(global.__cyberParentPolicy()); } catch (e) { pj = null; } }
            if (pj && pj.inherited && pj.declared) {
                parent.origin = String(pj.origin);
                parent.inherited = pj.inherited;
                parent.declared = pj.declared;
                po = parent.origin;
            }
            if (w === global && typeof global.__cyberFrameAllow === 'function') {
                var al = {};
                FEATURES.forEach(function (f) {
                    var v = null;
                    try { v = global.__cyberFrameAllow(f); } catch (e) { }
                    if (v === null || v === undefined) return;
                    var one = parseAllow(f + ' ' + v, origin, po);
                    if (one[f]) al[f] = one[f];
                });
                frame = { allow: al, allowfullscreen: false, sandboxed: false };
            }
        }
    } catch (e) { }
    var header = '';
    try { header = typeof global.__cyberPPHeader === 'function' && doc === global.document ? global.__cyberPPHeader() : ''; } catch (e) { }
    p = computePolicy(parent, frame, origin, header);
    DOC_POLICY.set(doc, p);
    return p;
}
function containerOf(fe, origin) {
    var src = fe.getAttribute('src'), parentOrigin = originOf(fe.ownerDocument.URL);
    try { if (fe.ownerDocument.defaultView) parentOrigin = fe.ownerDocument.defaultView.origin; } catch (e) { }
    var srcOrigin = origin;
    return { allow: parseAllow(fe.getAttribute('allow'), srcOrigin, parentOrigin), allowfullscreen: fe.hasAttribute('allowfullscreen'),
             sandboxed: fe.hasAttribute('sandbox') };
}
/* (an iframe's: what its next document would be allowed, by its src now) */
function framePolicy(fe) {
    var doc = fe.ownerDocument, pw = doc.defaultView, parent = pw && pw !== global && typeof pw.__cyberPPDoc === 'function' ? pw.__cyberPPDoc(doc) : documentPolicy(doc);
    var src = fe.getAttribute('src'), sd = fe.hasAttribute('srcdoc');
    var origin;
    if (sd || src === null || src === '' || /^about:/i.test(src)) origin = parent.origin;
    else { try { origin = originOf(new global.URL(src, doc.baseURI).href); } catch (e) { origin = 'null'; } }
    if (fe.hasAttribute('sandbox') && !/(^|\s)allow-same-origin(\s|$)/.test(fe.getAttribute('sandbox'))) origin = 'null';
    var c = containerOf(fe, origin);
    c.allow = parseAllow(fe.getAttribute('allow'), origin, parent.origin);
    return computePolicy(parent, c, origin, '');
}
function PermissionsPolicy() { throw new TypeError('Illegal constructor'); }
var PSRC = new WeakMap();
function policyOf(o) { var f = PSRC.get(o); if (!f) throw new TypeError('Illegal invocation'); return f(); }
var M = {
    allowsFeature: function allowsFeature(feature, origin) {
        var p = policyOf(this);
        if (arguments.length < 1) throw new TypeError("Failed to execute 'allowsFeature' on 'PermissionsPolicy': 1 argument required, but only 0 present.");
        var f = String(feature);
        if (FEATURES.indexOf(f) < 0) return false;
        var o = origin === undefined ? p.origin : originOf(String(origin));
        if (origin !== undefined && o === 'null') return false;
        return p.enabled(f, o);
    },
    features: function features() { policyOf(this); return FEATURES.slice(); },
    allowedFeatures: function allowedFeatures() { var p = policyOf(this); return FEATURES.filter(function (f) { return p.enabled(f, p.origin); }); },
    getAllowlistForFeature: function getAllowlistForFeature(feature) {
        var p = policyOf(this);
        if (arguments.length < 1) throw new TypeError("Failed to execute 'getAllowlistForFeature' on 'PermissionsPolicy': 1 argument required, but only 0 present.");
        return p.allowlist(String(feature));
    }
};
Object.keys(M).forEach(function (k) {
    Object.defineProperty(M[k], 'length', { value: k === 'features' || k === 'allowedFeatures' ? 0 : 1 });
    Object.defineProperty(PermissionsPolicy.prototype, k, { value: M[k], writable: true, enumerable: true, configurable: true });
});
Object.defineProperty(PermissionsPolicy.prototype, Symbol.toStringTag, { value: 'PermissionsPolicy', configurable: true });
Object.defineProperty(PermissionsPolicy, 'prototype', { writable: false });
Object.defineProperty(global, 'PermissionsPolicy', { value: PermissionsPolicy, writable: true, configurable: true });
var OBJ = new WeakMap();
function objFor(owner, src) {
    var o = OBJ.get(owner);
    if (!o) { o = Object.create(PermissionsPolicy.prototype); PSRC.set(o, src); OBJ.set(owner, o); }
    return o;
}
var docGet = function () {
    if (!(this instanceof global.Document)) throw new TypeError('Illegal invocation');
    var doc = this;
    return objFor(doc, function () { return documentPolicy(doc); });
};
docGet.__cyberPP = true;
Object.defineProperty(docGet, 'name', { value: 'get permissionsPolicy' });
Object.defineProperty(D, 'permissionsPolicy', { get: docGet, enumerable: true, configurable: true });
var fpGet = function () { return docGet.call(this); };
Object.defineProperty(fpGet, 'name', { value: 'get featurePolicy' });
Object.defineProperty(D, 'featurePolicy', { get: fpGet, enumerable: true, configurable: true });
var IF = global.HTMLIFrameElement && global.HTMLIFrameElement.prototype;
if (IF) {
    var ifGet = function () {
        if (!(this instanceof global.HTMLIFrameElement)) throw new TypeError('Illegal invocation');
        var fe = this;
        return objFor(fe, function () { return framePolicy(fe); });
    };
    Object.defineProperty(ifGet, 'name', { value: 'get permissionsPolicy' });
    Object.defineProperty(IF, 'permissionsPolicy', { get: ifGet, enumerable: true, configurable: true });
    var fp2 = function () { return ifGet.call(this); };
    Object.defineProperty(fp2, 'name', { value: 'get featurePolicy' });
    Object.defineProperty(IF, 'featurePolicy', { get: fp2, enumerable: true, configurable: true });
}
Object.defineProperty(global, '__cyberPPDoc', { configurable: true, value: documentPolicy });
/* (a feature a policy disallows, used: a permissions-policy-violation report, Permissions Policy 9; one only the
 * Permissions-Policy-Report-Only header disallows: allowed, reported with disposition "report") */
var ppReport = function (feature, disposition) {
    if (typeof global.__cyberQueueReport !== 'function') return;
    var href = '';
    try { href = String(global.location.href); } catch (e) { }
    try { global.__cyberQueueReport('permissions-policy-violation', { featureId: String(feature), sourceFile: href, lineNumber: 0, columnNumber: 0,
                                                                     disposition: disposition, allowAttribute: null, srcAttribute: null }); } catch (e) { }
};
var RO_POLICY = null;
Object.defineProperty(global, '__cyberPermissionsPolicyAllows', { configurable: true, value: function (feature) {
    var ok = true;
    try { ok = documentPolicy(global.document).enabled(feature, documentPolicy(global.document).origin); } catch (e) { return true; }
    if (!ok) { ppReport(feature, 'enforce'); return false; }
    var ro = '';
    try { ro = typeof global.__cyberPPROHeader === 'function' ? String(global.__cyberPPROHeader() || '') : ''; } catch (e) { }
    if (ro) {
        try {
            if (!RO_POLICY || RO_POLICY.doc !== global.document) RO_POLICY = { doc: global.document, p: computePolicy(null, null, documentPolicy(global.document).origin, ro) };
            if (!RO_POLICY.p.enabled(feature, RO_POLICY.p.origin)) ppReport(feature, 'report');
        } catch (e) { }
    }
    return true;
} });
})
