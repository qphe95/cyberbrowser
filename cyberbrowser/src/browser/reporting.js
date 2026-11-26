/*
 * reporting.js - the Reporting API's observable side (W3C Reporting 3-4): ReportingObserver, Report, ReportBody and the
 * bodies of CSP violation, test, deprecation and intervention reports.  __cyberQueueReport(type, body, url) is the
 * engine's "queue a report" (csp.js calls it per violation; testdriver's generate_test_report too): kept in the
 * realm's buffer (100 at most) and handed to the observers that want its type, in a task.  Windows and workers.
 * Installed by platform_api_install (fn(global, window)).
 */
(function (global, win) {
'use strict';
if (typeof global.ReportingObserver === 'function') return;
function TE(m) { return new TypeError(m); }
function isObj(x) { return x !== null && (typeof x === 'object' || typeof x === 'function'); }
function iface(name, C, parent) {
    Object.defineProperty(C, 'name', { value: name, configurable: true });
    C.prototype = Object.create(parent ? parent.prototype : Object.prototype);
    if (parent) Object.setPrototypeOf(C, parent);
    Object.defineProperty(C.prototype, 'constructor', { value: C, writable: true, configurable: true });
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
    Object.defineProperty(C, 'prototype', { writable: false, enumerable: false, configurable: false });
    Object.defineProperty(global, name, { value: C, writable: true, configurable: true });
}
function method(o, k, len, f) {
    Object.defineProperty(f, 'name', { value: k });
    Object.defineProperty(f, 'length', { value: len });
    Object.defineProperty(o, k, { value: f, writable: true, enumerable: true, configurable: true });
}
var D = new WeakMap();
var illegal = function (n) { return function () { throw TE("Failed to construct '" + n + "': Illegal constructor"); }; };
var attrs = function (C, keys) {
    keys.forEach(function (k) {
        var g = { [k]: function () { var d = D.get(this); if (!d || !(k in d)) throw TE('Illegal invocation'); return d[k]; } }[k];
        Object.defineProperty(g, 'name', { value: 'get ' + k });
        Object.defineProperty(C.prototype, k, { get: g, enumerable: true, configurable: true });
    });
    /* ([Default] toJSON: the attributes, its parents' too) */
    method(C.prototype, 'toJSON', 0, function toJSON() {
        var d = D.get(this);
        if (!d) throw TE('Illegal invocation');
        var o = {};
        for (var k in d) { var v = d[k]; o[k] = v && typeof v === 'object' && typeof v.toJSON === 'function' ? v.toJSON() : v; }
        return o;
    });
};
var ReportBody = illegal('ReportBody');
iface('ReportBody', ReportBody, null);
method(ReportBody.prototype, 'toJSON', 0, function toJSON() { if (!D.has(this)) throw TE('Illegal invocation'); return {}; });
var bodyClass = function (name, keys) {
    var C = illegal(name);
    iface(name, C, ReportBody);
    attrs(C, keys);
    return C;
};
var CSPViolationReportBody = bodyClass('CSPViolationReportBody', ['documentURL', 'referrer', 'blockedURL', 'effectiveDirective', 'originalPolicy',
    'sourceFile', 'sample', 'disposition', 'statusCode', 'lineNumber', 'columnNumber']);
var TestReportBody = bodyClass('TestReportBody', ['message']);
var DeprecationReportBody = bodyClass('DeprecationReportBody', ['id', 'anticipatedRemoval', 'message', 'sourceFile', 'lineNumber', 'columnNumber']);
var InterventionReportBody = bodyClass('InterventionReportBody', ['id', 'message', 'sourceFile', 'lineNumber', 'columnNumber']);
var PermissionsPolicyViolationReportBody = bodyClass('PermissionsPolicyViolationReportBody', ['featureId', 'sourceFile', 'lineNumber', 'columnNumber',
    'disposition', 'allowAttribute', 'srcAttribute']);
var BODIES = { 'permissions-policy-violation': PermissionsPolicyViolationReportBody, 'csp-violation': CSPViolationReportBody, test: TestReportBody, deprecation: DeprecationReportBody, intervention: InterventionReportBody };
var Report = illegal('Report');
iface('Report', Report, null);
attrs(Report, ['type', 'url', 'body']);

var make = function (C, d) { var o = Object.create(C.prototype); D.set(o, d); return o; };
var buffer = [], observers = [];
var deliverQueued = false;
var deliver = function () {
    deliverQueued = false;
    observers.slice().forEach(function (ob) {
        var s = D.get(ob);
        if (!s || !s.queue.length || !s.active) return;
        var list = s.queue.splice(0);
        try { s.cb.call(ob, list, ob); } catch (e) { if (typeof global.reportError === 'function') global.reportError(e); }
    });
};
var schedule = function () { if (!deliverQueued) { deliverQueued = true; global.setTimeout(deliver, 0); } };
var wants = function (s, type) { return !s.types || s.types.indexOf(type) >= 0; };
/* (Reporting API 3: the document's Reporting-Endpoints, name="URL" pairs of a structured dictionary; a report for one
 * of them goes there as application/reports+json, a task later) */
var endpointsOf = function () {
    var h = '';
    try { h = typeof global.__cyberREHeader === 'function' ? String(global.__cyberREHeader() || '') : ''; } catch (e) { h = ''; }
    var m = {}, re = /([a-z*][a-z0-9_.*-]*)\s*=\s*"((?:[^"\\]|\\.)*)"/g, x;
    var base = '';
    try { base = String(global.location.href); } catch (e) { }
    while ((x = re.exec(h))) {
        var u;
        try { u = new global.URL(x[2].replace(/\\(.)/g, '$1'), base); } catch (e) { continue; }
        /* (a potentially trustworthy URL only) */
        if (u.protocol !== 'https:' && !/^(localhost|127\.0\.0\.1|\[::1\])$/.test(u.hostname)) continue;
        if (!(x[1] in m)) m[x[1]] = u.href;
    }
    return m;
};
var outbox = [], outboxQueued = false;
var flushOutbox = function () {
    outboxQueued = false;
    var byUrl = {};
    outbox.splice(0).forEach(function (o) { (byUrl[o.url] = byUrl[o.url] || []).push(o.report); });
    Object.keys(byUrl).forEach(function (u) {
        if (typeof global.fetch !== 'function') return;
        try {
            global.fetch(u, { method: 'POST', body: JSON.stringify(byUrl[u]), headers: { 'Content-Type': 'application/reports+json' },
                              mode: 'cors', credentials: 'same-origin', keepalive: true }).catch(function () { });
        } catch (e) { }
    });
};
var sendToEndpoint = function (group, type, url, body) {
    var ep = endpointsOf()[group];
    if (!ep) return;
    var plain = {};
    if (body) for (var k in body) plain[k] = body[k];
    var ua = '';
    try { ua = String(global.navigator.userAgent); } catch (e) { }
    outbox.push({ url: ep, report: { age: 0, body: plain, type: String(type), url: url, user_agent: ua } });
    if (!outboxQueued) { outboxQueued = true; global.setTimeout(flushOutbox, 0); }
};
Object.defineProperty(global, '__cyberReportEndpoint', { configurable: true, value: sendToEndpoint });
var queueReport = function (type, body, url, group) {
    if (group && body) {
        var u0 = url === undefined ? (function () { try { return String(global.location.href); } catch (e) { return ''; } })() : String(url);
        try { sendToEndpoint(String(group), type, u0, body); } catch (e) { }
    }
    var C = BODIES[type], b = null;
    if (body && C) b = make(C, body);
    else if (body && isObj(body) && D.has(body)) b = body;
    var r = make(Report, { type: String(type), url: url === undefined ? (function () { try { return String(global.location.href); } catch (e) { return ''; } })() : String(url), body: b });
    buffer.push(r);
    if (buffer.length > 100) buffer.shift();
    observers.forEach(function (ob) { var s = D.get(ob); if (s.active && wants(s, r.type)) s.queue.push(r); });
    schedule();
    return r;
};
Object.defineProperty(global, '__cyberQueueReport', { configurable: true, value: queueReport });

var ReportingObserver = function (callback, options) {
    if (!new.target) throw TE("Failed to construct 'ReportingObserver': Please use the 'new' operator");
    if (arguments.length < 1) throw TE("Failed to construct 'ReportingObserver': 1 argument required, but only 0 present.");
    if (typeof callback !== 'function') throw TE("Failed to construct 'ReportingObserver': The callback provided as parameter 1 is not a function.");
    var o = options === undefined || options === null ? {} : options;
    if (!isObj(o)) throw TE("Failed to construct 'ReportingObserver': The provided value is not of type 'ReportingObserverOptions'.");
    var types = o.types;
    if (types !== undefined) {
        if (!isObj(types) || typeof types[Symbol.iterator] !== 'function') throw TE("Failed to read the 'types' property: The provided value cannot be converted to a sequence.");
        types = Array.from(types, String);
    }
    var self = Object.create(new.target.prototype);
    D.set(self, { cb: callback, types: types === undefined ? null : types, buffered: !!o.buffered, queue: [], active: false });
    return self;
};
iface('ReportingObserver', ReportingObserver, null);
Object.defineProperty(ReportingObserver, 'length', { value: 1 });
var stO = function (o) { var s = D.get(o); if (!s || !('cb' in s)) throw TE('Illegal invocation'); return s; };
method(ReportingObserver.prototype, 'observe', 0, function observe() {
    var s = stO(this);
    if (s.active) return;
    s.active = true;
    observers.push(this);
    if (s.buffered) {
        s.buffered = false;
        buffer.forEach(function (r) { if (wants(s, r.type)) s.queue.push(r); });
        if (s.queue.length) schedule();
    }
});
method(ReportingObserver.prototype, 'disconnect', 0, function disconnect() {
    var s = stO(this);
    s.active = false;
    var i = observers.indexOf(this);
    if (i >= 0) observers.splice(i, 1);
});
method(ReportingObserver.prototype, 'takeRecords', 0, function takeRecords() { return stO(this).queue.splice(0); });
})(typeof globalThis !== 'undefined' ? globalThis : this, typeof window !== 'undefined' ? window : undefined);
