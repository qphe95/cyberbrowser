/*
 * trusted_types.js - Trusted Types (W3C, https://w3c.github.io/trusted-types/dist/spec/): TrustedHTML,
 * TrustedScript, TrustedScriptURL, TrustedTypePolicy and the realm's TrustedTypePolicyFactory (trustedTypes), whose
 * createPolicy keeps to the CSP trusted-types directive (csp.js: its policies and violation reports).  The sinks'
 * checks (require-trusted-types-for) are not here.  Installed by platform_api_install (fn(global, window)), in
 * windows and workers.
 */
(function (global, win) {
'use strict';
if (typeof global.TrustedHTML === 'function') return;

function TE(m) { return new TypeError(m); }
function isObj(x) { return x !== null && (typeof x === 'object' || typeof x === 'function'); }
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
function iface(name, C) {
    Object.defineProperty(C, 'name', { value: name, configurable: true });
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
    Object.defineProperty(C, 'prototype', { writable: false, enumerable: false, configurable: false });
    Object.defineProperty(global, name, { value: C, writable: true, configurable: true });
}
function illegal(name) { return function () { throw TE("Failed to construct '" + name + "': Illegal constructor"); }; }

/* ================================================================ the trusted types */
var DATA = new WeakMap();
/* (a trusted value made in another window's realm -- Google Docs makes its TrustedHTML with the top page's policy and
 * sets it into an element in one of its frames, which Chrome takes: each realm has its own DATA, so a value not in
 * this one's is looked for in its parents', through __cyberTTLookup, which only reads) */
function dataOf(o) {
    var d = DATA.get(o);
    if (d || !win) return d;
    try {
        for (var w = win, k = 0; k < 32; k++) {
            var p = w.parent;
            if (!p || p === w) break;
            w = p;
            if (typeof p.__cyberTTLookup === 'function' && (d = p.__cyberTTLookup(o))) return d;
        }
    } catch (e) { }
    return undefined;
}
if (win) Object.defineProperty(global, '__cyberTTLookup', { value: function (o) {
    var d = isObj(o) ? DATA.get(o) : null;
    return d ? { type: d.type, value: d.value } : null;
} });
function trustedClass(name) {
    var C = illegal(name);
    iface(name, C);
    var str = function () { var d = DATA.get(this); if (!d || d.type !== name) throw TE('Illegal invocation'); return d.value; };
    methods(C.prototype, { toString: str, toJSON: function () { return str.call(this); } });
    return C;
}
var TrustedHTML = trustedClass('TrustedHTML'), TrustedScript = trustedClass('TrustedScript'), TrustedScriptURL = trustedClass('TrustedScriptURL');
function make(C, name, value) { var o = Object.create(C.prototype); DATA.set(o, { type: name, value: value }); return o; }
function isType(v, name) { var d = isObj(v) ? dataOf(v) : null; return !!d && d.type === name; }
/* fromLiteral (tentative): a template literal with no substitutions, its one string as the value (TrustedHTML's
 * normalized: parsed and serialized) */
[[TrustedHTML, 'TrustedHTML'], [TrustedScript, 'TrustedScript'], [TrustedScriptURL, 'TrustedScriptURL']].forEach(function (p) {
    var C = p[0], name = p[1];
    var f = { fromLiteral: function (templateStringsArray) {
        var t = templateStringsArray;
        var lit = isObj(t) && Array.isArray(t) && Object.isFrozen(t) && arguments.length === 1 && t.length === 1 &&
                  Object.prototype.hasOwnProperty.call(t, 'raw') && Array.isArray(t.raw) && Object.isFrozen(t.raw) && t.raw.length === 1;
        if (!lit) throw TE("Failed to execute 'fromLiteral' on '" + name + "': The argument is not a literal template string.");
        var v = String(t[0]);
        if (name === 'TrustedHTML' && global.document && global.document.createElement) {
            var tp = global.document.createElement('template');
            bypass++;
            try { tp.innerHTML = v; v = tp.innerHTML; } finally { bypass--; }
        }
        return make(C, name, v);
    } }.fromLiteral;
    Object.defineProperty(C, 'fromLiteral', { value: f, writable: true, configurable: true, enumerable: true });
});
if (win) { var TrustedHTMLParserOptions = illegal('TrustedHTMLParserOptions'); iface('TrustedHTMLParserOptions', TrustedHTMLParserOptions); }

/* ================================================================ policies */
var PS = new WeakMap();
var TrustedTypePolicy = illegal('TrustedTypePolicy');
iface('TrustedTypePolicy', TrustedTypePolicy);
function ps(o) { var s = PS.get(o); if (!s) throw TE('Illegal invocation'); return s; }
function create(self, key, C, name, args) {
    var s = ps(self), fn = s.options[key];
    if (args.length < 1) throw TE("Failed to execute '" + key + "' on 'TrustedTypePolicy': 1 argument required, but only 0 present.");
    if (typeof fn !== 'function') throw TE("Failed to execute '" + key + "' on 'TrustedTypePolicy': Policy " + s.name + "'s TrustedTypePolicyOptions did not specify a '" + key + "' member.");
    var a = Array.prototype.slice.call(args);
    a[0] = String(a[0]);
    var r = fn.apply(undefined, a);
    return make(C, name, r === undefined || r === null ? '' : (name === 'TrustedScriptURL' ? toUSV(String(r)) : String(r)));
}
function toUSV(s) { return typeof s.toWellFormed === 'function' ? s.toWellFormed() : s; }
getters(TrustedTypePolicy.prototype, { name: function () { return ps(this).name; } });
methods(TrustedTypePolicy.prototype, {
    createHTML: function (input) { return create(this, 'createHTML', TrustedHTML, 'TrustedHTML', arguments); },
    createScript: function (input) { return create(this, 'createScript', TrustedScript, 'TrustedScript', arguments); },
    createScriptURL: function (input) { return create(this, 'createScriptURL', TrustedScriptURL, 'TrustedScriptURL', arguments); }
}, { createHTML: 1, createScript: 1, createScriptURL: 1 });
if (win) methods(TrustedTypePolicy.prototype, {
    createParserOptions: function (options) {
        var s = ps(this), fn = s.options.createParserOptions;
        if (typeof fn !== 'function') throw TE("Failed to execute 'createParserOptions' on 'TrustedTypePolicy': Policy " + s.name + "'s TrustedTypePolicyOptions did not specify a 'createParserOptions' member.");
        var r = fn.apply(undefined, [options === undefined ? {} : options].concat(Array.prototype.slice.call(arguments, 1)));
        var o = Object.create(TrustedHTMLParserOptions.prototype);
        DATA.set(o, { type: 'TrustedHTMLParserOptions', value: r });
        return o;
    }
}, { createParserOptions: 0 });

/* ================================================================ the factory */
var TrustedTypePolicyFactory = illegal('TrustedTypePolicyFactory');
iface('TrustedTypePolicyFactory', TrustedTypePolicyFactory);
var factory = Object.create(TrustedTypePolicyFactory.prototype);
var created = [], defaultPolicy = null;
var emptyHTML = make(TrustedHTML, 'TrustedHTML', ''), emptyScript = make(TrustedScript, 'TrustedScript', '');
var KEYWORD = /^'(none|allow-duplicates)'$/;
/* (CSP: "should Trusted Type policy creation be blocked", each policy with a trusted-types directive) */
function creationBlocked(name) {
    var csp = global.__cyberCsp, list = [];
    try { list = csp && csp.policies ? csp.policies() : []; } catch (e) { list = []; }
    var blocked = false;
    list.forEach(function (p) {
        var d = p.directives['trusted-types'];
        if (!d) return;
        var tokens = d.filter(function (t) { return t; });
        var allowDup = tokens.some(function (t) { return t.toLowerCase() === "'allow-duplicates'"; });
        var none = tokens.length === 0 || tokens.some(function (t) { return t.toLowerCase() === "'none'"; }) &&
            tokens.every(function (t) { return KEYWORD.test(t.toLowerCase()); });
        /* (a token that is no tt-policy-name names nothing) */
        var ok = !none && (tokens.indexOf('*') >= 0 || (tokens.indexOf(name) >= 0 && /^[A-Za-z0-9#=_\/@.%-]+$/.test(name)));
        if (ok && created.indexOf(name) >= 0 && !allowDup) ok = false;
        if (ok) return;
        if (csp && typeof csp.violate === 'function') csp.violate(p, 'trusted-types', 'trusted-types-policy', null, name);
        if (p.disposition !== 'report') blocked = true;
    });
    return blocked;
}
var ON = null;
function handlerNames() {
    if (ON) return ON;
    ON = Object.create(null);
    ['HTMLElement', 'SVGElement', 'SVGAnimationElement', 'MathMLElement', 'Element', 'Document', 'Window', 'HTMLBodyElement', 'HTMLFrameSetElement', 'GlobalEventHandlers', 'WindowEventHandlers'].forEach(function (n) {
        var C = global[n];
        var p = C && C.prototype;
        if (!p) return;
        Object.getOwnPropertyNames(p).forEach(function (k) { if (/^on[a-z]/.test(k)) ON[k] = true; });
    });
    try { Object.getOwnPropertyNames(global).forEach(function (k) { if (/^on[a-z]/.test(k)) ON[k] = true; }); } catch (e) { }
    return ON;
}
var HTML_NS = 'http://www.w3.org/1999/xhtml', SVG_NS = 'http://www.w3.org/2000/svg', XLINK_NS = 'http://www.w3.org/1999/xlink';
function nsOf(v) { return v === undefined || v === null || v === '' ? null : String(v); }
methods(TrustedTypePolicyFactory.prototype, {
    createPolicy: function (policyName, policyOptions) {
        if (this !== factory) throw TE('Illegal invocation');
        if (arguments.length < 1) throw TE("Failed to execute 'createPolicy' on 'TrustedTypePolicyFactory': 1 argument required, but only 0 present.");
        var name = String(policyName);
        var o = policyOptions === undefined || policyOptions === null ? {} : policyOptions;
        if (!isObj(o)) throw TE("Failed to execute 'createPolicy' on 'TrustedTypePolicyFactory': The provided value is not of type 'TrustedTypePolicyOptions'.");
        var opts = {};
        ['createHTML', 'createScript', 'createScriptURL', 'createParserOptions'].forEach(function (k) {
            var v = o[k];
            if (v !== undefined && v !== null && typeof v !== 'function') throw TE("Failed to execute 'createPolicy': The provided callback '" + k + "' is not a function.");
            if (typeof v === 'function') opts[k] = v;
        });
        if (creationBlocked(name)) throw TE("Failed to execute 'createPolicy' on 'TrustedTypePolicyFactory': Policy \"" + name + "\" disallowed.");
        if (name === 'default' && defaultPolicy) throw TE("Failed to execute 'createPolicy' on 'TrustedTypePolicyFactory': Policy \"default\" already exists.");
        var p = Object.create(TrustedTypePolicy.prototype);
        PS.set(p, { name: name, options: opts });
        created.push(name);
        if (name === 'default') defaultPolicy = p;
        return p;
    },
    isHTML: function (value) { fchk(this, 'isHTML', arguments); return isType(value, 'TrustedHTML'); },
    isScript: function (value) { fchk(this, 'isScript', arguments); return isType(value, 'TrustedScript'); },
    isScriptURL: function (value) { fchk(this, 'isScriptURL', arguments); return isType(value, 'TrustedScriptURL'); },
    getAttributeType: function (tagName, attribute, elementNs, attrNs) {
        if (this !== factory) throw TE('Illegal invocation');
        if (arguments.length < 2) throw TE("Failed to execute 'getAttributeType' on 'TrustedTypePolicyFactory': 2 arguments required.");
        var t = String(tagName).toLowerCase(), a = String(attribute).toLowerCase();
        var en = elementNs === undefined || elementNs === '' ? HTML_NS : nsOf(elementNs), an = nsOf(attrNs);
        if (an === null && /^on/.test(a) && handlerNames()[a]) return 'TrustedScript';
        if (en === HTML_NS) {
            if (t === 'iframe' && a === 'srcdoc' && an === null) return 'TrustedHTML';
            if (t === 'script' && a === 'src' && an === null) return 'TrustedScriptURL';
        }
        if (en === SVG_NS && t === 'script' && a === 'href' && (an === null || an === XLINK_NS)) return 'TrustedScriptURL';
        return null;
    },
    getPropertyType: function (tagName, property, elementNs) {
        if (this !== factory) throw TE('Illegal invocation');
        if (arguments.length < 2) throw TE("Failed to execute 'getPropertyType' on 'TrustedTypePolicyFactory': 2 arguments required.");
        var t = String(tagName).toLowerCase(), p = String(property);
        var en = elementNs === undefined || elementNs === '' ? HTML_NS : nsOf(elementNs);
        if (en === HTML_NS) {
            if (t === 'iframe' && p === 'srcdoc') return 'TrustedHTML';
            if (t === 'script' && (p === 'innerText' || p === 'textContent' || p === 'text')) return 'TrustedScript';
            if (t === 'script' && p === 'src') return 'TrustedScriptURL';
        }
        if (p === 'innerHTML' || p === 'outerHTML') return 'TrustedHTML';
        return null;
    }
}, { createPolicy: 1, isHTML: 1, isScript: 1, isScriptURL: 1, getAttributeType: 2, getPropertyType: 2 });
getters(TrustedTypePolicyFactory.prototype, {
    emptyHTML: function () { if (this !== factory) throw TE('Illegal invocation'); return emptyHTML; },
    emptyScript: function () { if (this !== factory) throw TE('Illegal invocation'); return emptyScript; },
    defaultPolicy: function () { if (this !== factory) throw TE('Illegal invocation'); return defaultPolicy; }
});
/* (the factory's operations: on the factory, their required argument given) */
function fchk(self, k, args) {
    if (self !== factory) throw TE('Illegal invocation');
    if (args.length < 1) throw TE("Failed to execute '" + k + "' on 'TrustedTypePolicyFactory': 1 argument required, but only 0 present.");
}
var getTT = function () { if (this !== undefined && this !== null && this !== global) throw TE('Illegal invocation'); return factory; };
Object.defineProperty(getTT, 'name', { value: 'get trustedTypes' });
Object.defineProperty(global, 'trustedTypes', { get: getTT, enumerable: true, configurable: true });
/* ================================================================ sinks */
/* (the realm's policies with require-trusted-types-for 'script', csp.js) */
function ttPolicies() {
    var csp = global.__cyberCsp, l = [];
    try { l = csp && csp.policies ? csp.policies() : []; } catch (e) { l = []; }
    return l.filter(function (p) {
        var d = p.directives['require-trusted-types-for'];
        return d && d.some(function (t) { return t.toLowerCase() === "'script'"; });
    });
}
var bypass = 0;
var CREATE = { TrustedHTML: 'createHTML', TrustedScript: 'createScript', TrustedScriptURL: 'createScriptURL' };
/* Trusted Types "get Trusted Type compliant string": a value of the type, the default policy's result, else a
 * violation (and a TypeError where enforced).  expected "handler": an event handler attribute, if attr is one. */
/* (the HTML setters whose markup the default policy's createParserOptions may also vet: a sanitizer it returns is applied) */
var PARSE_SINKS = { 'Element innerHTML': 1, 'ShadowRoot innerHTML': 1, 'Element outerHTML': 1, 'Element insertAdjacentHTML': 1, 'Range createContextualFragment': 1 };
/* (an XML document's markup: no parser options there) */
function xmlDocOf(el) { try { var d = el && (el.nodeType === 9 ? el : el.ownerDocument); return !!d && d.contentType !== 'text/html'; } catch (e) { return false; } }
function hasSanitizer(o) {
    var s = o && o.sanitizer;
    if (s === undefined || s === null) return false;
    if (isObj(s) && !(global.Sanitizer && s instanceof global.Sanitizer)) return Object.keys(s).length > 0;
    return true;
}
/* (markup through a sanitizer, back to markup: what a setter given a vetted sanitizer parses) */
function sanitizedMarkup(html, san, el) {
    var d = (el && el.ownerDocument) || global.document;
    var t = d.createElement('template');
    bypass++;
    try { t.setHTMLUnsafe(String(html), { sanitizer: san }); return t.innerHTML; } finally { bypass--; }
}
function ttViolation(sink, sample) {
    var csp = global.__cyberCsp, enforce = false;
    ttPolicies().forEach(function (p) {
        if (csp && typeof csp.violate === 'function') csp.violate(p, 'require-trusted-types-for', 'trusted-types-sink', null, sink + '|' + sample);
        if (p.disposition !== 'report') enforce = true;
    });
    return enforce;
}
/* Trusted Types "get Trusted Types-compliant parser options": options with a sanitizer or runScripts true are the default
 * policy's createParserOptions' to vet (given a copy, its sanitizer a Sanitizer); without one they are a violation. */
function parserOptions(html, options, sink, el) {
    var raw = function (h) { var d = isObj(h) ? dataOf(h) : null; return d && d.type === 'TrustedHTML' ? d.value : null; };
    var od = isObj(options) ? dataOf(options) : null;
    if (od && od.type === 'TrustedHTMLParserOptions') { var r0 = raw(html); return { html: r0 !== null ? r0 : String(html), options: od.value }; }
    if (bypass || !ttPolicies().length) return { html: html, options: options };
    var n = {}, vet = false;
    if (isObj(options)) {
        var san = options.sanitizer, rs = options.runScripts;
        if (san !== undefined) {
            vet = typeof san === 'string' || (global.Sanitizer && san instanceof global.Sanitizer) || (isObj(san) && Object.keys(san).length > 0);
            var so = san;
            if (global.Sanitizer && !(san instanceof global.Sanitizer)) { try { so = new global.Sanitizer(san); } catch (e) { so = san; } }
            n.sanitizer = so;
        }
        if (rs !== undefined && sink !== 'Document parseHTMLUnsafe') { n.runScripts = !!rs; if (rs) vet = true; }
    }
    var cpo = defaultPolicy ? PS.get(defaultPolicy).options.createParserOptions : null;
    if (typeof cpo === 'function') {
        var o = cpo.call(undefined, n, 'TrustedHTMLParserOptions', sink);
        /* (no object: a violation, an exception where enforced; reported only, the markup goes on as it would without) */
        if (!isObj(o)) {
            if (ttViolation(sink, '')) throw TE("Failed to execute '" + sink.split(' ').pop() + "': the default policy's createParserOptions did not return an object.");
            return { html: compliant('TrustedHTML', html, sink, el), options: options };
        }
        var rv = raw(html);
        return { html: rv !== null ? rv : String(html), options: o };
    }
    if (vet && ttViolation(sink, '')) throw TE("Failed to execute '" + sink.split(' ').pop() + "': This document requires 'TrustedHTMLParserOptions' for these parser options.");
    return { html: compliant('TrustedHTML', html, sink, el), options: options };
}
/* (a streaming unsafe sink's options: no markup to vet up front, so, enforced, the default policy's createParserOptions
 * decides them, and without one it is a violation) */
function streamOptions(options, sink) {
    var od = isObj(options) ? dataOf(options) : null;
    if (od && od.type === 'TrustedHTMLParserOptions') return od.value;
    if (bypass || !ttPolicies().length) return options;
    var n = {};
    if (isObj(options)) {
        var san = options.sanitizer, rs = options.runScripts;
        if (san !== undefined) {
            var so = san;
            if (global.Sanitizer && !(san instanceof global.Sanitizer) && typeof san !== 'string') { try { so = new global.Sanitizer(san); } catch (e) { so = san; } }
            n.sanitizer = so;
        }
        if (rs !== undefined) n.runScripts = !!rs;
    }
    var cpo = defaultPolicy ? PS.get(defaultPolicy).options.createParserOptions : null;
    var what = sink.split(' ').pop();
    if (typeof cpo === 'function') {
        var o = cpo.call(undefined, n, 'TrustedHTMLParserOptions', sink);
        if (!isObj(o)) {
            if (ttViolation(sink, '')) throw TE("Failed to execute '" + what + "': the default policy's createParserOptions did not return an object.");
            return options;
        }
        return o;
    }
    if (ttViolation(sink, '')) throw TE("Failed to execute '" + what + "': This document requires 'TrustedHTMLParserOptions' assignment.");
    return options;
}
function compliant(expected, input, sink, el, attr) {
    if (bypass) return String(input);
    if (sink === 'Element innerHTML' && el && global.ShadowRoot && el instanceof global.ShadowRoot) sink = 'ShadowRoot innerHTML';
    /* (an HTML setter: the default policy's createParserOptions first, where it has one) */
    if (expected === 'TrustedHTML' && defaultPolicy && PARSE_SINKS[sink] && typeof PS.get(defaultPolicy).options.createParserOptions === 'function' && !xmlDocOf(el) && ttPolicies().length) {
        /* (the options the setter parses with: no scripts run, but a contextual fragment's) */
        var po = PS.get(defaultPolicy).options.createParserOptions.call(undefined, { runScripts: sink === 'Range createContextualFragment' }, 'TrustedHTMLParserOptions', sink);
        if (!isObj(po) && ttViolation(sink, '')) throw TE("Failed to set '" + sink + "': the default policy's createParserOptions did not return an object.");
        if (isObj(po) && hasSanitizer(po)) {
            var dv = isObj(input) ? dataOf(input) : null;
            return sanitizedMarkup(dv && dv.type === 'TrustedHTML' ? dv.value : String(input), po.sanitizer, el);
        }
    }
    if (expected === 'handler') {
        var a = String(attr || '').toLowerCase();
        if (!handlerNames()[a]) return input;
        expected = 'TrustedScript';
        sink = 'Element ' + a;
    }
    var d = isObj(input) ? dataOf(input) : null;
    if (d && d.type === expected) return d.value;
    var req = ttPolicies();
    if (!req.length) return typeof input === 'string' ? input : String(input);
    var s = String(input), conv = null;
    if (defaultPolicy) {
        var fn = PS.get(defaultPolicy).options[CREATE[expected]];
        if (typeof fn === 'function') {
            var r = fn.call(undefined, s, expected, sink);
            conv = r === undefined || r === null ? null : String(r);
        }
    }
    if (conv !== null) return conv;
    var csp = global.__cyberCsp, enforce = false, sample = sink + '|' + s.slice(0, 40);
    req.forEach(function (p) {
        if (csp && typeof csp.violate === 'function') csp.violate(p, 'require-trusted-types-for', 'trusted-types-sink', null, sample);
        if (p.disposition !== 'report') enforce = true;
    });
    if (enforce) throw TE("Failed to set '" + sink + "': This document requires '" + expected + "' assignment.");
    return s;
}
Object.defineProperty(global, '__cyberTTCompliant', { configurable: true, value: compliant });
/* (DOMParser's parseFromString: a TrustedHTML sink, HTML "DOMParser" step 1) */
(function () {
    var DPP = global.DOMParser && global.DOMParser.prototype;
    var pfs = DPP && DPP.parseFromString;
    if (typeof pfs !== 'function') return;
    var w = { parseFromString: function parseFromString(string, type) {
        if (arguments.length < 2 || !(this instanceof global.DOMParser)) return pfs.apply(this, arguments);
        var t = String(type);
        if (!/^(text\/html|text\/xml|application\/xml|application\/xhtml\+xml|image\/svg\+xml)$/.test(t)) return pfs.apply(this, arguments);
        return pfs.call(this, compliant('TrustedHTML', string, 'DOMParser parseFromString', null), type);
    } }.parseFromString;
    Object.defineProperty(w, 'length', { value: pfs.length });
    /* (the engine's own parses: not the page's sink) */
    Object.defineProperty(global, '__cyberParseDoc', { configurable: true, value: function (s, ty) { return pfs.call(new global.DOMParser(), s, ty); } });
    Object.defineProperty(DPP, 'parseFromString', { configurable: true, enumerable: true, writable: true, value: w });
})();
/* (document.write and writeln: TrustedHTML sinks, Trusted Types "Document write": the arguments joined, all TrustedHTML or else
 * the whole text made compliant) */
/* (run again each time the engine puts its own write methods in: html_media_extract.c install_document_write) */
Object.defineProperty(global, '__cyberTTWrapWrite', { configurable: true, value: function () {
    var DP = global.Document && global.Document.prototype, doc = global.document;
    ['write', 'writeln'].forEach(function (k) {
        [DP, doc].forEach(function (o) {
            if (!o) return;
            var pd = Object.getOwnPropertyDescriptor(o, k);
            if (!pd || typeof pd.value !== 'function' || pd.value.__cyberTT) return;
            var orig = pd.value;
            var w = { w: function () {
                if (bypass || !ttPolicies().length) return orig.apply(this, arguments);
                var all = true, text = '';
                for (var i = 0; i < arguments.length; i++) {
                    var v = arguments[i], dv = isObj(v) ? dataOf(v) : null;
                    if (dv && dv.type === 'TrustedHTML') text += dv.value;
                    else { all = false; text += String(v); }
                }
                if (!all) text = compliant('TrustedHTML', text, 'Document ' + k, this);
                return orig.call(this, text);
            } }.w;
            Object.defineProperty(w, 'name', { value: k });
            Object.defineProperty(w, 'length', { value: orig.length });
            Object.defineProperty(w, '__cyberTT', { value: true });
            pd.value = w;
            Object.defineProperty(o, k, pd);
        });
    });
} });
global.__cyberTTWrapWrite();
/* (setTimeout / setInterval with code: a TrustedScript's text, else the string made compliant for the sink) */
Object.defineProperty(global, '__cyberTTTimer', { configurable: true, value: function (v, interval) {
    var d = isObj(v) ? dataOf(v) : null;
    if (d && d.type === 'TrustedScript') return d.value;
    var sink = (win ? 'Window' : 'WorkerGlobalScope') + (interval ? ' setInterval' : ' setTimeout');
    return compliant('TrustedScript', v, sink, null);
} });
/* HTMLScriptElement's text, innerText and textContent: TrustedScript sinks that set the script's [[ScriptText]]
 * (__cyberScriptTrust, dom_api.c: what a script runs unvetted); text set any other way is the default policy's to vet */
(function () {
    var SC = global.HTMLScriptElement, SP = SC && SC.prototype;
    if (!SP || !global.Node) return;
    var desc = function (o, k) { for (; o; o = Object.getPrototypeOf(o)) { var d = Object.getOwnPropertyDescriptor(o, k); if (d) return d; } return null; };
    var tc = desc(global.Node.prototype, 'textContent'), it = global.HTMLElement ? desc(global.HTMLElement.prototype, 'innerText') : null;
    var trust = function (el) { if (typeof global.__cyberScriptTrust === 'function') global.__cyberScriptTrust(el); };
    var sinkSet = function (name, base) {
        return { [name]: function (v) {
            var t = v === null ? '' : compliant('TrustedScript', v, 'HTMLScriptElement ' + name, this);
            base.call(this, t);
            trust(this);
        } }[name];
    };
    var def = function (name, base) {
        if (!base || !base.set) return;
        var g = base.get;
        var setf = sinkSet(name, base.set);
        Object.defineProperty(setf, 'name', { value: 'set ' + name });
        Object.defineProperty(SP, name, { configurable: true, enumerable: true, get: g, set: setf });
    };
    def('textContent', tc);
    def('innerText', it);
    var src = desc(SP, 'src');
    if (src && src.set) {
        var ss = { src: function (v) { var c = compliant('TrustedScriptURL', v, 'HTMLScriptElement src', this); bypass++; try { src.set.call(this, c); } finally { bypass--; } } }.src;
        Object.defineProperty(ss, 'name', { value: 'set src' });
        Object.defineProperty(SP, 'src', { configurable: true, enumerable: true, get: src.get, set: ss });
    }
    if (tc) def('text', { get: function text() { return tc.get.call(this); }, set: tc.set });
})();
Object.defineProperty(global, '__cyberTTBypass', { configurable: true, value: function (f) { bypass++; try { return f(); } finally { bypass--; } } });

/* (the engine's: a value's trusted type data, the default policy's) */
Object.defineProperty(global, '__cyberTrustedTypes', { configurable: true, value: {
    typeOf: function (v) { var d = isObj(v) ? dataOf(v) : null; return d ? d.type : null; },
    valueOf: function (v) { var d = isObj(v) ? dataOf(v) : null; return d ? d.value : null; },
    defaultPolicy: function () { return defaultPolicy; },
    required: function () { return !bypass && ttPolicies().length > 0; },
    parserOptions: parserOptions,
    streamOptions: streamOptions,
    parserOptionsFn: function () { var f = defaultPolicy ? PS.get(defaultPolicy).options.createParserOptions : null; return typeof f === 'function' ? f : null; }
} });
})(typeof globalThis !== 'undefined' ? globalThis : this, typeof window !== 'undefined' ? window : undefined);
