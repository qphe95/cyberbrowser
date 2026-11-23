/*
 * importmap.js - a window's import map (HTML 8.1.5.3 "Import maps") as the spec parses and applies it: "parse an
 * import map string" (specifier maps normalized and sorted, scopes, integrity), "merge" into the realm's map, and
 * "resolve a module specifier" (scopes from the most specific, then the top-level imports; a bare specifier no map
 * resolves: a TypeError), used by import.meta.resolve (js_quickjs.c __cyberMetaResolve).  The parser hands it each
 * <script type="importmap"> (html_media_extract.c __cyberImportMapScript).  Installed by platform_api_install
 * (fn(global, window)).
 */
(function (global, win) {
'use strict';
if (!win || typeof global.__cyberMetaResolve === 'function') return;
var URLC = global.URL;
function TE(m) { return new TypeError(m); }
function isObj(x) { return x !== null && typeof x === 'object' && !Array.isArray(x); }
function parseURL(s, base) { try { return base === undefined ? new URLC(s) : new URLC(s, base); } catch (e) { return null; } }
var SPECIAL = { 'ftp:': 1, 'file:': 1, 'http:': 1, 'https:': 1, 'ws:': 1, 'wss:': 1 };

var map = { imports: [], scopes: [], integrity: {} };   /* (imports: [[key, url-or-null]] sorted; scopes: [[prefix, imports]]) */
function codeUnitDesc(a, b) { return a[0] < b[0] ? 1 : a[0] > b[0] ? -1 : 0; }

/* ("resolve a URL-like module specifier") */
function urlLike(spec, base) {
    if (spec.indexOf('/') === 0 || spec.indexOf('./') === 0 || spec.indexOf('../') === 0) return parseURL(spec, base);
    return parseURL(spec);
}
/* ("normalize a specifier key") */
function normKey(key, base) {
    if (key === '') return null;
    var u = urlLike(key, base);
    return u ? u.href : key;
}
/* ("sort and normalize a specifier map") */
function specifierMap(obj, base) {
    var out = [];
    Object.keys(obj).forEach(function (k) {
        var nk = normKey(k, base);
        if (nk === null) return;
        var v = obj[k];
        if (typeof v !== 'string') { out.push([nk, null]); return; }
        var addr = urlLike(v, base);
        if (!addr) { out.push([nk, null]); return; }
        if (k.charAt(k.length - 1) === '/' && addr.href.charAt(addr.href.length - 1) !== '/') { out.push([nk, null]); return; }
        out.push([nk, addr.href]);
    });
    /* (a key normalized twice: the last one's) */
    var seen = {}, uniq = [];
    for (var i = out.length - 1; i >= 0; i--) if (!seen[out[i][0]]) { seen[out[i][0]] = 1; uniq.push(out[i]); }
    return uniq.sort(codeUnitDesc);
}
/* ("parse an import map string"): the map, or throws (SyntaxError for JSON, TypeError for the rest) */
function parseMap(text, base) {
    var parsed = JSON.parse(text);
    if (!isObj(parsed)) throw TE('An import map must be a JSON object.');
    var imports = [], scopes = [], integrity = {};
    if ('imports' in parsed) {
        if (!isObj(parsed.imports)) throw TE("An import map's \"imports\" must be a JSON object.");
        imports = specifierMap(parsed.imports, base);
    }
    if ('scopes' in parsed) {
        if (!isObj(parsed.scopes)) throw TE("An import map's \"scopes\" must be a JSON object.");
        Object.keys(parsed.scopes).forEach(function (prefix) {
            var v = parsed.scopes[prefix];
            if (!isObj(v)) throw TE('Each scope of an import map must be a JSON object.');
            var pu = parseURL(prefix, base);
            if (!pu) return;
            scopes.push([pu.href, specifierMap(v, base)]);
        });
        scopes.sort(codeUnitDesc);
    }
    if ('integrity' in parsed) {
        if (!isObj(parsed.integrity)) throw TE("An import map's \"integrity\" must be a JSON object.");
        Object.keys(parsed.integrity).forEach(function (k) {
            var u = urlLike(k, base);
            if (u && typeof parsed.integrity[k] === 'string') integrity[u.href] = parsed.integrity[k];
        });
    }
    return { imports: imports, scopes: scopes, integrity: integrity };
}
/* ("merge existing and new import maps", simplified: earlier entries win) */
function merge(m) {
    var have = {};
    map.imports.forEach(function (e) { have[e[0]] = 1; });
    m.imports.forEach(function (e) { if (!have[e[0]]) map.imports.push(e); });
    map.imports.sort(codeUnitDesc);
    m.scopes.forEach(function (sc) {
        var cur = null;
        for (var i = 0; i < map.scopes.length; i++) if (map.scopes[i][0] === sc[0]) cur = map.scopes[i];
        if (!cur) { map.scopes.push([sc[0], sc[1].slice()]); return; }
        var h = {};
        cur[1].forEach(function (e) { h[e[0]] = 1; });
        sc[1].forEach(function (e) { if (!h[e[0]]) cur[1].push(e); });
        cur[1].sort(codeUnitDesc);
    });
    map.scopes.sort(codeUnitDesc);
    Object.keys(m.integrity).forEach(function (k) { if (!(k in map.integrity)) map.integrity[k] = m.integrity[k]; });
}
/* ("resolve an imports match") */
function importsMatch(normalized, asURL, entries) {
    for (var i = 0; i < entries.length; i++) {
        var key = entries[i][0], res = entries[i][1];
        if (key === normalized) {
            if (res === null) throw TE('The specifier "' + normalized + '" was blocked by a null entry of the import map.');
            return res;
        }
        if (key.charAt(key.length - 1) === '/' && normalized.indexOf(key) === 0 && (!asURL || SPECIAL[asURL.protocol])) {
            if (res === null) throw TE('The specifier "' + normalized + '" was blocked by a null entry of the import map.');
            var after = normalized.slice(key.length);
            var u = parseURL(after, res);
            if (!u) throw TE('The specifier "' + normalized + '" could not be resolved through the import map.');
            if (u.href.indexOf(res) !== 0) throw TE('The specifier "' + normalized + '" backtracks above its prefix.');
            return u.href;
        }
    }
    return null;
}
function resolveSpecifier(spec, base) {
    var asURL = urlLike(spec, base);
    var normalized = asURL ? asURL.href : spec;
    for (var i = 0; i < map.scopes.length; i++) {
        var p = map.scopes[i][0];
        if (p === base || (p.charAt(p.length - 1) === '/' && base.indexOf(p) === 0)) {
            var r = importsMatch(normalized, asURL, map.scopes[i][1]);
            if (r !== null) return r;
        }
    }
    var t = importsMatch(normalized, asURL, map.imports);
    if (t !== null) return t;
    if (asURL) return asURL.href;
    throw TE('Failed to resolve module specifier "' + spec + '". Relative references must start with either "/", "./", or "../".');
}

/* (a <script type="importmap"> the parser met: its map registered, or its error event, or the window's) */
Object.defineProperty(global, '__cyberImportMapScript', { configurable: true, value: function (el) {
    var fire = function (target, ev) { if (global.__cyberDispatchTrusted) global.__cyberDispatchTrusted(target, ev); else target.dispatchEvent(ev); };
    if (el.hasAttribute('src')) {
        global.setTimeout(function () { fire(el, new global.Event('error')); }, 0);
        return;
    }
    var base = global.document.baseURI;
    try { merge(parseMap(el.textContent, base)); }
    catch (e) {
        /* ("report an exception" at the window) */
        if (typeof global.reportError === 'function') { try { global.reportError(e); } catch (e2) { } }
    }
} });
Object.defineProperty(global, '__cyberResolveModule', { configurable: true, value: resolveSpecifier });
/* (import.meta.resolve for a module of URL url: an inline one's base is the document's) */
Object.defineProperty(global, '__cyberMetaResolve', { configurable: true, value: function (meta, url) {
    var inline = global.document && (url === global.document.URL || url === global.location.href);
    var f = { resolve: function (specifier) {
        if (!arguments.length) throw TE("Failed to execute 'resolve': 1 argument required, but only 0 present.");
        var base = inline ? global.document.baseURI : url;
        return resolveSpecifier(String(specifier), base);
    } }.resolve;
    Object.defineProperty(meta, 'resolve', { value: f, writable: true, enumerable: true, configurable: true });
} });
})(typeof globalThis !== 'undefined' ? globalThis : this, typeof window !== 'undefined' ? window : undefined);
