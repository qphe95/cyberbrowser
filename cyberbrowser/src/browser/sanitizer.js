/*
 * sanitizer.js - HTML sanitization (HTML 8.6, the Sanitizer API): Sanitizer
 * with its configuration (canonicalized, validated, edited by its methods),
 * the safe default and baseline configurations, the sanitize walk, and the
 * methods that parse markup into a node through it: setHTML, appendHTML,
 * prependHTML, beforeHTML, afterHTML, replaceWithHTML and their Unsafe
 * variants, Document.parseHTML and parseHTMLUnsafe.  Installed in each realm
 * by platform_api_install (browser/platform_api.c), as fn(global, window).
 */
(function (global, win) {
'use strict';
if (!global.Element || !global.document) return;
var HTML = 'http://www.w3.org/1999/xhtml', SVG = 'http://www.w3.org/2000/svg', MATH = 'http://www.w3.org/1998/Math/MathML', XLINK = 'http://www.w3.org/1999/xlink';
function TE(m) { return new TypeError(m); }
function isObj(x) { return x !== null && (typeof x === 'object' || typeof x === 'function'); }

/* ---- the built-in configurations ---- */
var NSK = { h: HTML, s: SVG, m: MATH };
var DEFAULT_ELEMENTS = ["m:a=href,hreflang,type","m:math","m:merror","m:mfrac","m:mi","m:mmultiscripts","m:mn","m:mo=fence,form,largeop,lspace,maxsize,minsize,movablelimits,rspace,separator,stretchy,symmetric","m:mover=accent","m:mpadded=depth,height,lspace,voffset,width","m:mphantom","m:mprescripts","m:mroot","m:mrow","m:ms","m:mspace=depth,height,width","m:msqrt","m:mstyle","m:msub","m:msubsup","m:msup","m:mtable","m:mtd=columnspan,rowspan","m:mtext","m:mtr","m:munder=accentunder","m:munderover=accent,accentunder","m:semantics","h:a=href,hreflang,type","h:abbr","h:address","h:article","h:aside","h:b","h:bdi","h:bdo","h:blockquote=cite","h:body","h:br","h:caption","h:cite","h:code","h:col=span","h:colgroup=span","h:data=value","h:dd","h:del=cite,datetime","h:dfn","h:div","h:dl","h:dt","h:em","h:figcaption","h:figure","h:footer","h:h1","h:h2","h:h3","h:h4","h:h5","h:h6","h:head","h:header","h:hgroup","h:hr","h:html","h:i","h:ins=cite,datetime","h:kbd","h:li=value","h:main","h:mark","h:menu","h:nav","h:ol=reversed,start,type","h:p","h:pre","h:q","h:rp","h:rt","h:ruby","h:s","h:samp","h:search","h:section","h:small","h:span","h:strong","h:sub","h:sup","h:table","h:tbody","h:td=colspan,headers,rowspan","h:tfoot","h:th=abbr,colspan,headers,rowspan,scope","h:thead","h:time=datetime","h:title","h:tr","h:u","h:ul","h:var","h:wbr","s:a=href,hreflang,type","s:circle=cx,cy,pathLength,r","s:defs","s:desc","s:ellipse=cx,cy,pathLength,rx,ry","s:foreignObject=height,width,x,y","s:g","s:line=pathLength,x1,x2,y1,y2","s:marker=markerHeight,markerUnits,markerWidth,orient,preserveAspectRatio,refX,refY,viewBox","s:metadata","s:path=d,pathLength","s:polygon=pathLength,points","s:polyline=pathLength,points","s:rect=height,pathLength,rx,ry,width,x,y","s:svg=height,preserveAspectRatio,viewBox,width,x,y","s:text=dx,dy,lengthAdjust,rotate,textLength,x,y","s:textPath=lengthAdjust,method,path,side,spacing,startOffset,textLength","s:title","s:tspan=dx,dy,lengthAdjust,rotate,textLength,x,y"];
var DEFAULT_ATTRS = ["alignment-baseline","baseline-shift","clip-path","clip-rule","color","color-interpolation","cursor","dir","direction","display","displaystyle","dominant-baseline","fill","fill-opacity","fill-rule","font-family","font-size","font-size-adjust","font-stretch","font-style","font-variant","font-weight","lang","letter-spacing","marker-end","marker-mid","marker-start","mathbackground","mathcolor","mathsize","opacity","paint-order","pointer-events","scriptlevel","shape-rendering","stop-color","stop-opacity","stroke","stroke-dasharray","stroke-dashoffset","stroke-linecap","stroke-linejoin","stroke-miterlimit","stroke-opacity","stroke-width","text-anchor","text-decoration","text-overflow","text-rendering","title","transform","transform-origin","unicode-bidi","vector-effect","visibility","white-space","word-spacing","writing-mode"];
function defaultConfig() {
    return {
        elements: DEFAULT_ELEMENTS.map(function (s) {
            var eq = s.indexOf('='), head = eq < 0 ? s : s.slice(0, eq);
            return { name: head.slice(2), namespace: NSK[head[0]],
                attributes: eq < 0 ? [] : s.slice(eq + 1).split(',').map(function (a) { return { name: a, namespace: null }; }) };
        }),
        processingInstructions: [],
        attributes: DEFAULT_ATTRS.map(function (a) { return { name: a, namespace: null }; }),
        comments: false, dataAttributes: false, javascriptURLs: false
    };
}
var BASELINE_ELEMENTS = [[HTML, 'base'], [HTML, 'embed'], [HTML, 'frame'], [HTML, 'iframe'], [HTML, 'object'], [HTML, 'script'], [SVG, 'script'], [SVG, 'use']];
/* (event handler content attributes: the realm's on* names, and the ones it may lack) */
var EVENT_HANDLERS = null;
function eventHandlers() {
    if (EVENT_HANDLERS) return EVENT_HANDLERS;
    var set = {};
    ['abort', 'afterprint', 'animationcancel', 'animationend', 'animationiteration', 'animationstart', 'auxclick', 'beforecopy', 'beforecut',
     'beforeinput', 'beforematch', 'beforepaste', 'beforeprint', 'beforetoggle', 'beforeunload', 'blur', 'cancel', 'canplay', 'canplaythrough',
     'change', 'click', 'close', 'command', 'contentvisibilityautostatechange', 'contextlost', 'contextmenu', 'contextrestored', 'copy',
     'cuechange', 'cut', 'dblclick', 'drag', 'dragend', 'dragenter', 'dragexit', 'dragleave', 'dragover', 'dragstart', 'drop', 'durationchange',
     'emptied', 'ended', 'error', 'focus', 'focusin', 'focusout', 'formdata', 'fullscreenchange', 'fullscreenerror', 'gotpointercapture',
     'hashchange', 'input', 'invalid', 'keydown', 'keypress', 'keyup', 'languagechange', 'load', 'loadeddata', 'loadedmetadata', 'loadend',
     'loadstart', 'lostpointercapture', 'message', 'messageerror', 'mousedown', 'mouseenter', 'mouseleave', 'mousemove', 'mouseout',
     'mouseover', 'mouseup', 'mousewheel', 'offline', 'online', 'pagehide', 'pagereveal', 'pageshow', 'pageswap', 'paste', 'pause', 'play',
     'playing', 'pointercancel', 'pointerdown', 'pointerenter', 'pointerleave', 'pointermove', 'pointerout', 'pointerover', 'pointerrawupdate',
     'pointerup', 'popstate', 'progress', 'ratechange', 'rejectionhandled', 'reset', 'resize', 'scroll', 'scrollend', 'scrollsnapchange',
     'scrollsnapchanging', 'search', 'securitypolicyviolation', 'seeked', 'seeking', 'select', 'selectionchange', 'selectstart', 'slotchange',
     'stalled', 'storage', 'submit', 'suspend', 'timeupdate', 'toggle', 'touchcancel', 'touchend', 'touchmove', 'touchstart',
     'transitioncancel', 'transitionend', 'transitionrun', 'transitionstart', 'unhandledrejection', 'unload', 'volumechange', 'waiting',
     'webkitanimationend', 'webkitanimationiteration', 'webkitanimationstart', 'webkittransitionend', 'wheel', 'begin', 'end', 'repeat',
     'focusable', 'activate', 'zoom', 'overscroll', 'show', 'visibilitychange', 'readystatechange', 'freeze', 'resume', 'prerenderingchange']
        .forEach(function (n) { set['on' + n] = 1; });
    [global.HTMLElement, global.SVGElement, global.MathMLElement, global.Element, global.Document, global.Window, global.Node].forEach(function (C) {
        for (var p = C && C.prototype; p && p !== Object.prototype; p = Object.getPrototypeOf(p))
            Object.getOwnPropertyNames(p).forEach(function (k) { if (/^on[a-z]+$/.test(k)) set[k] = 1; });
    });
    EVENT_HANDLERS = Object.keys(set).sort();
    return EVENT_HANDLERS;
}

/* ---- canonical items ---- */
function seq(v, what) {
    if (!isObj(v) || typeof v[Symbol.iterator] !== 'function') throw TE("Failed to read the '" + what + "' property from 'SanitizerConfig': The provided value cannot be converted to a sequence.");
    return Array.from(v);
}
function canonName(x, defNs) {
    if (!isObj(x)) return { name: String(x), namespace: defNs };
    var name = x.name, ns = x.namespace;
    if (name === undefined) throw TE("Failed to read the 'name' property: Required member is undefined.");
    name = String(name);
    ns = ns === undefined ? defNs : ns === null ? null : String(ns);
    if (ns === '') ns = null;
    return { name: name, namespace: ns };
}
function canonAttr(x) { return canonName(x, null); }
function canonElement(x) { return canonName(x, HTML); }
function canonElementWithAttrs(x) {
    var attrs = isObj(x) && x.attributes !== undefined ? seq(x.attributes, 'attributes').map(canonAttr) : undefined;
    var r = canonElement(x);
    var rem = isObj(x) && x.removeAttributes !== undefined ? seq(x.removeAttributes, 'removeAttributes').map(canonAttr) : undefined;
    if (attrs !== undefined) r.attributes = attrs;
    if (rem !== undefined) r.removeAttributes = rem;
    if (attrs === undefined && rem === undefined) r.removeAttributes = [];
    return r;
}
function canonPI(x) {
    if (!isObj(x)) return { target: String(x) };
    if (x.target === undefined) throw TE("Failed to read the 'target' property: Required member is undefined.");
    return { target: String(x.target) };
}
function same(a, b) { return a.name === b.name && a.namespace === b.namespace; }
function idx(list, x) { for (var i = 0; list && i < list.length; i++) if (same(list[i], x)) return i; return -1; }
function contains(list, x) { return idx(list, x) >= 0; }
function piIdx(list, x) { for (var i = 0; list && i < list.length; i++) if (list[i].target === x.target) return i; return -1; }
function removeFrom(list, x) { var i = idx(list, x); if (i < 0) return false; list.splice(i, 1); return true; }
function dupes(list) { for (var i = 0; list && i < list.length; i++) for (var j = i + 1; j < list.length; j++) if (same(list[i], list[j])) return true; return false; }
function piDupes(list) { for (var i = 0; list && i < list.length; i++) for (var j = i + 1; j < list.length; j++) if (list[i].target === list[j].target) return true; return false; }
function intersects(a, b) { return (a || []).some(function (x) { return contains(b, x); }); }
function isData(a) { return a.namespace === null && /^data-/.test(a.name); }
function has(o, k) { return Object.prototype.hasOwnProperty.call(o, k); }
var NON_REPLACEABLE = [{ name: 'html', namespace: HTML }, { name: 'svg', namespace: SVG }, { name: 'math', namespace: MATH }];

/* ---- SanitizerConfig: the dictionary as given, canonicalized, valid ---- */
function convertConfig(c) {
    if (c === undefined || c === null) return {};
    if (!isObj(c)) throw TE("Failed to construct 'Sanitizer': The provided value is not of type '(SanitizerConfig or SanitizerPresets)'.");
    var r = {}, v;
    v = c.attributes; if (v !== undefined) r.attributes = seq(v, 'attributes').map(canonAttr);
    v = c.comments; if (v !== undefined) r.comments = !!v;
    v = c.dataAttributes; if (v !== undefined) r.dataAttributes = !!v;
    v = c.elements; if (v !== undefined) r.elements = seq(v, 'elements').map(canonElementWithAttrs);
    v = c.javascriptURLs; if (v !== undefined) r.javascriptURLs = !!v;
    v = c.processingInstructions; if (v !== undefined) r.processingInstructions = seq(v, 'processingInstructions').map(canonPI);
    v = c.removeAttributes; if (v !== undefined) r.removeAttributes = seq(v, 'removeAttributes').map(canonAttr);
    v = c.removeElements; if (v !== undefined) r.removeElements = seq(v, 'removeElements').map(canonElement);
    v = c.removeProcessingInstructions; if (v !== undefined) r.removeProcessingInstructions = seq(v, 'removeProcessingInstructions').map(canonPI);
    v = c.replaceWithChildrenElements; if (v !== undefined) r.replaceWithChildrenElements = seq(v, 'replaceWithChildrenElements').map(canonElement);
    return r;
}
function canonicalize(c, permissive) {
    if (!has(c, 'elements') && !has(c, 'removeElements')) c.removeElements = [];
    if (!has(c, 'attributes') && !has(c, 'removeAttributes')) c.removeAttributes = [];
    if (!has(c, 'processingInstructions') && !has(c, 'removeProcessingInstructions')) {
        if (permissive) c.removeProcessingInstructions = [];
        else c.processingInstructions = [];
    }
    if (!has(c, 'comments')) c.comments = permissive;
    if (has(c, 'attributes') && !has(c, 'dataAttributes')) c.dataAttributes = permissive;
    if (!has(c, 'javascriptURLs')) c.javascriptURLs = permissive;
    return c;
}
function valid(c) {
    if (has(c, 'elements') && has(c, 'removeElements')) return false;
    if (has(c, 'processingInstructions') && has(c, 'removeProcessingInstructions')) return false;
    if (has(c, 'attributes') && has(c, 'removeAttributes')) return false;
    if (dupes(c.elements || c.removeElements)) return false;
    if (dupes(c.replaceWithChildrenElements)) return false;
    if (piDupes(c.processingInstructions || c.removeProcessingInstructions)) return false;
    if (dupes(c.attributes || c.removeAttributes)) return false;
    if (c.replaceWithChildrenElements) {
        if (intersects(c.replaceWithChildrenElements, NON_REPLACEABLE)) return false;
        if (intersects(c.elements || c.removeElements, c.replaceWithChildrenElements)) return false;
    }
    if (c.attributes) {
        if (c.elements) for (var i = 0; i < c.elements.length; i++) {
            var e = c.elements[i];
            if (dupes(e.attributes) || dupes(e.removeAttributes)) return false;
            if (intersects(c.attributes, e.attributes)) return false;
            if ((e.removeAttributes || []).some(function (a) { return !contains(c.attributes, a); })) return false;
            if (c.dataAttributes && (e.attributes || []).some(isData)) return false;
        }
        if (c.dataAttributes && c.attributes.some(isData)) return false;
    } else {
        if (c.elements) for (var k = 0; k < c.elements.length; k++) {
            var el = c.elements[k];
            if (has(el, 'attributes') && has(el, 'removeAttributes')) return false;
            if (dupes(el.attributes) || dupes(el.removeAttributes)) return false;
            if (intersects(c.removeAttributes, el.attributes) || intersects(c.removeAttributes, el.removeAttributes)) return false;
        }
        if (has(c, 'dataAttributes')) return false;
    }
    return true;
}
function deepCopy(c) { return JSON.parse(JSON.stringify(c)); }
function configure(dict, permissive) {
    var c = canonicalize(deepCopy(dict), permissive);
    if (!valid(c)) throw TE("Failed to construct 'Sanitizer': The configuration is not valid.");
    return c;
}

/* ---- the configuration's edits (HTML 8.6.3) ---- */
function removeElement(c, e) {
    var modified = removeFrom(c.replaceWithChildrenElements, e);
    if (c.elements) {
        if (removeFrom(c.elements, e)) return true;
        return modified;
    }
    if (contains(c.removeElements, e)) return modified;
    c.removeElements.push(e);
    return true;
}
function removeAttribute(c, a) {
    if (c.attributes) {
        var modified = removeFrom(c.attributes, a);
        if (c.elements) c.elements.forEach(function (e) {
            if (removeFrom(e.attributes, a)) modified = true;
            if (removeFrom(e.removeAttributes, a)) modified = true;
        });
        return modified;
    }
    if (contains(c.removeAttributes, a)) return false;
    if (c.elements) c.elements.forEach(function (e) { removeFrom(e.attributes, a); removeFrom(e.removeAttributes, a); });
    c.removeAttributes.push(a);
    return true;
}
function removeUnsafe(c) {
    var result = false;
    BASELINE_ELEMENTS.forEach(function (p) { if (removeElement(c, { name: p[1], namespace: p[0] })) result = true; });
    eventHandlers().forEach(function (n) { if (removeAttribute(c, { name: n, namespace: null })) result = true; });
    if (c.javascriptURLs) { result = true; c.javascriptURLs = false; }
    return result;
}
function sameJSON(a, b) { return JSON.stringify(a) === JSON.stringify(b); }
function allowElement(c, e) {
    if (c.elements) {
        var modified = removeFrom(c.replaceWithChildrenElements, e);
        if (c.attributes) {
            if (e.attributes) {
                e.attributes = e.attributes.filter(function (a, i, l) { return !contains(c.attributes, a) && idx(l, a) === i; });
                if (c.dataAttributes) e.attributes = e.attributes.filter(function (a) { return !isData(a); });
            }
            if (e.removeAttributes) e.removeAttributes = e.removeAttributes.filter(function (a, i, l) { return contains(c.attributes, a) && idx(l, a) === i; });
        } else {
            if (e.attributes) e.attributes = e.attributes.filter(function (a, i, l) { return !contains(c.removeAttributes, a) && idx(l, a) === i; });
            if (e.removeAttributes) e.removeAttributes = e.removeAttributes.filter(function (a, i, l) { return !contains(c.removeAttributes, a) && idx(l, a) === i; });
        }
        var i = idx(c.elements, e);
        if (i < 0) { c.elements.push(e); return true; }
        if (sameJSON(c.elements[i], e)) return modified;
        c.elements[i] = e;
        return true;
    }
    if ((e.attributes && e.attributes.length) || (e.removeAttributes && e.removeAttributes.length)) return false;
    var m = removeFrom(c.replaceWithChildrenElements, e);
    if (!contains(c.removeElements, e)) return m;
    removeFrom(c.removeElements, e);
    return true;
}
function replaceWithChildren(c, e) {
    if (contains(NON_REPLACEABLE, e)) return false;
    var modified = removeFrom(c.elements, e);
    if (removeFrom(c.removeElements, e)) modified = true;
    if (!c.replaceWithChildrenElements) c.replaceWithChildrenElements = [];
    if (!contains(c.replaceWithChildrenElements, e)) { c.replaceWithChildrenElements.push(e); return true; }
    return modified;
}
function allowAttribute(c, a) {
    if (c.attributes) {
        if (c.dataAttributes && isData(a)) return false;
        if (contains(c.attributes, a)) return false;
        if (c.elements) c.elements.forEach(function (e) { removeFrom(e.attributes, a); });
        c.attributes.push(a);
        return true;
    }
    if (!contains(c.removeAttributes, a)) return false;
    removeFrom(c.removeAttributes, a);
    return true;
}
function cmpItems(a, b) {
    if (a.namespace === null) { if (b.namespace !== null) return -1; }
    else if (b.namespace === null) return 1;
    else if (a.namespace !== b.namespace) return a.namespace < b.namespace ? -1 : 1;
    return a.name < b.name ? -1 : a.name > b.name ? 1 : 0;
}
function sortedConfig(c) {
    c = deepCopy(c);
    var sortL = function (l) { if (l) l.sort(cmpItems); };
    if (c.elements) { c.elements.forEach(function (e) { sortL(e.attributes); sortL(e.removeAttributes); }); sortL(c.elements); }
    else sortL(c.removeElements);
    sortL(c.replaceWithChildrenElements);
    var pis = c.processingInstructions || c.removeProcessingInstructions;
    if (pis) pis.sort(function (a, b) { return a.target < b.target ? -1 : a.target > b.target ? 1 : 0; });
    sortL(c.attributes || c.removeAttributes);
    return c;
}

/* ---- Sanitizer ---- */
var CFG = new WeakMap();
function cfg(s) { var c = CFG.get(s); if (!c) throw TE('Illegal invocation'); return c; }
function presetOrConfig(v, what) {
    if (typeof v === 'string') {
        if (v !== 'default') throw TE("Failed to " + what + ": The provided value '" + v + "' is not a valid enum value of type SanitizerPresets.");
        return defaultConfig();
    }
    if (v !== undefined && v !== null && !isObj(v)) {
        v = String(v);
        if (v !== 'default') throw TE("Failed to " + what + ": The provided value '" + v + "' is not a valid enum value of type SanitizerPresets.");
        return defaultConfig();
    }
    return convertConfig(v);
}
function Sanitizer(configuration) {
    if (!new.target) throw TE("Failed to construct 'Sanitizer': Please use the 'new' operator, this DOM object constructor cannot be called as a function.");
    var dict = configuration === undefined ? defaultConfig() : presetOrConfig(configuration, "construct 'Sanitizer'");
    CFG.set(this, configure(dict, true));
}
function method(name, len, f) {
    var fn = { f: function () {
        var c = cfg(this);
        if (arguments.length < len) throw TE("Failed to execute '" + name + "' on 'Sanitizer': " + len + ' argument required, but only ' + arguments.length + ' present.');
        return f(c, arguments[0]);
    } }.f;
    Object.defineProperty(fn, 'name', { value: name });
    Object.defineProperty(fn, 'length', { value: len });
    Object.defineProperty(Sanitizer.prototype, name, { value: fn, writable: true, enumerable: true, configurable: true });
}
method('get', 0, function (c) { return sortedConfig(c); });
method('allowElement', 1, function (c, x) { return allowElement(c, canonElementWithAttrs(x)); });
method('removeElement', 1, function (c, x) { return removeElement(c, canonElement(x)); });
method('replaceElementWithChildren', 1, function (c, x) { return replaceWithChildren(c, canonElement(x)); });
method('allowProcessingInstruction', 1, function (c, x) {
    var p = canonPI(x);
    if (c.processingInstructions) { if (piIdx(c.processingInstructions, p) >= 0) return false; c.processingInstructions.push(p); return true; }
    var i = piIdx(c.removeProcessingInstructions, p);
    if (i < 0) return false;
    c.removeProcessingInstructions.splice(i, 1);
    return true;
});
method('removeProcessingInstruction', 1, function (c, x) {
    var p = canonPI(x);
    if (c.processingInstructions) { var i = piIdx(c.processingInstructions, p); if (i < 0) return false; c.processingInstructions.splice(i, 1); return true; }
    if (piIdx(c.removeProcessingInstructions, p) >= 0) return false;
    c.removeProcessingInstructions.push(p);
    return true;
});
method('allowAttribute', 1, function (c, x) { return allowAttribute(c, canonAttr(x)); });
method('removeAttribute', 1, function (c, x) { return removeAttribute(c, canonAttr(x)); });
method('setComments', 1, function (c, v) { v = !!v; if (c.comments === v) return false; c.comments = v; return true; });
method('setDataAttributes', 1, function (c, v) {
    v = !!v;
    if (!c.attributes) return false;
    if (c.dataAttributes === v) return false;
    if (v) {
        if (c.elements) c.elements.forEach(function (e) { if (e.attributes) e.attributes = e.attributes.filter(function (a) { return !isData(a); }); });
        c.attributes = c.attributes.filter(function (a) { return !isData(a); });
    }
    c.dataAttributes = v;
    return true;
});
method('setJavascriptURLs', 1, function (c, v) { v = !!v; if (c.javascriptURLs === v) return false; c.javascriptURLs = v; return true; });
method('removeUnsafe', 0, function (c) { return removeUnsafe(c); });
Object.defineProperty(Sanitizer, 'prototype', { writable: false });
Object.defineProperty(Sanitizer.prototype, Symbol.toStringTag, { value: 'Sanitizer', configurable: true });
Object.defineProperty(global, 'Sanitizer', { value: Sanitizer, writable: true, configurable: true, enumerable: false });

/* (get a sanitizer config from options) */
function configFromOptions(options, safe, what) {
    var input = null;
    if (options !== undefined && options !== null && !isObj(options)) throw TE("Failed to execute '" + what + "': The provided value is not of type 'SetHTMLOptions'.");
    var s = options ? options.sanitizer : undefined;
    if (s !== undefined) input = s;
    else if (!safe) return null;
    else input = 'default';
    var dict;
    if (isObj(input) && CFG.has(input)) dict = deepCopy(CFG.get(input));
    else dict = presetOrConfig(input, "execute '" + what + "'");
    var c = configure(dict, !safe);
    if (safe) removeUnsafe(c);
    return c;
}

/* ---- sanitize (HTML 13.4) ---- */
function isJavascriptURL(v) {
    try { return new global.URL(v).protocol === 'javascript:'; } catch (e) { return false; }
}
function prepare(c) {
    var key = function (ns, n) { return (ns === null ? '' : ns) + '\u0001' + n; };
    var setOf = function (l) { var s = {}; (l || []).forEach(function (x) { s[key(x.namespace, x.name)] = 1; }); return s; };
    var p = { c: c, key: key, rwc: c.replaceWithChildrenElements ? setOf(c.replaceWithChildrenElements) : null,
        els: null, rem: c.removeElements ? setOf(c.removeElements) : null,
        attrs: c.attributes ? setOf(c.attributes) : null, remAttrs: c.removeAttributes ? setOf(c.removeAttributes) : null };
    if (c.elements) {
        p.els = {};
        c.elements.forEach(function (e) { p.els[key(e.namespace, e.name)] = { attrs: e.attributes ? setOf(e.attributes) : null, rem: e.removeAttributes ? setOf(e.removeAttributes) : null }; });
    }
    return p;
}
function action(p, ln, ns) {
    var k = p.key(ns, ln);
    if (p.rwc && p.rwc[k]) return 'replace';
    if (p.els) { if (!p.els[k]) return 'remove'; }
    else if (p.rem && p.rem[k]) return 'remove';
    return 'keep';
}
function allowsAttr(p, ln, ns, value, eln, ens) {
    var c = p.c, ak = p.key(ns, ln), entry = p.els ? p.els[p.key(ens, eln)] : null;
    if (entry && entry.rem && entry.rem[ak]) return false;
    if (p.attrs) {
        if (!(p.attrs[ak] || (entry && entry.attrs && entry.attrs[ak]) || (c.dataAttributes && ns === null && /^data-/.test(ln)))) return false;
    } else {
        if (entry && entry.attrs && !entry.attrs[ak]) return false;
        if (p.remAttrs && p.remAttrs[ak]) return false;
    }
    if (c.javascriptURLs) return true;
    if (ns === null && ln === 'href' && ens === HTML && (eln === 'a' || eln === 'area') && isJavascriptURL(value)) return false;
    if (ns === null && ens === HTML && ((eln === 'form' && ln === 'action') || ((eln === 'button' || eln === 'input') && ln === 'formaction')) && isJavascriptURL(value)) return false;
    if (ens === SVG && eln === 'a' && ln === 'href' && (ns === null || ns === XLINK) && isJavascriptURL(value)) return false;
    if (ens === MATH && ln === 'href' && (ns === null || ns === XLINK) && isJavascriptURL(value)) return false;
    if (ens === SVG && ns === null && ln === 'attributeName' && (eln === 'animate' || eln === 'animateTransform' || eln === 'set') && (value === 'href' || value === 'xlink:href')) return false;
    return true;
}
function allowsPI(c, target) {
    if (c.processingInstructions) return piIdx(c.processingInstructions, { target: target }) >= 0;
    if (c.removeProcessingInstructions && piIdx(c.removeProcessingInstructions, { target: target }) >= 0) return false;
    return true;
}
function sanitizeCore(node, p) {
    var kids = Array.prototype.slice.call(node.childNodes), replaced = false;
    for (var i = 0; i < kids.length; i++) {
        var child = kids[i];
        if (child.parentNode !== node) continue;
        var t = child.nodeType;
        if (t === 3 || t === 10) continue;
        if (t === 8) { if (!p.c.comments) node.removeChild(child); continue; }
        if (t === 7) { if (!allowsPI(p.c, child.target)) node.removeChild(child); continue; }
        if (t !== 1) { node.removeChild(child); continue; }
        var ln = child.localName, ns = child.namespaceURI;
        var a = action(p, ln, ns);
        if (a === 'remove') { node.removeChild(child); continue; }
        if (a === 'replace') {
            sanitizeCore(child, p);
            var frag = child.ownerDocument.createDocumentFragment();
            while (child.firstChild) frag.appendChild(child.firstChild);
            node.replaceChild(frag, child);
            replaced = true;
            continue;
        }
        if (ns === HTML && ln === 'template' && child.content) sanitizeCore(child.content, p);
        var csr = child.shadowRoot || child.__shadowRoot;
        if (csr) sanitizeCore(csr, p);
        var attrs = Array.prototype.slice.call(child.attributes), droppedIs = false;
        for (var j = 0; j < attrs.length; j++) {
            var at = attrs[j];
            if (!allowsAttr(p, at.localName, at.namespaceURI, at.value, ln, ns)) {
                if (at.localName === 'is' && !at.namespaceURI) droppedIs = true;
                child.removeAttributeNode(at);
            }
        }
        /* (its is= gone: its "is value" too, an element made afresh, so no customized built-in upgrades it) */
        if (droppedIs) {
            var fresh = child.ownerDocument.createElementNS(ns, child.prefix ? child.prefix + ':' + ln : ln);
            for (var ra = 0; ra < child.attributes.length; ra++) {
                var a2 = child.attributes[ra];
                if (a2.namespaceURI) fresh.setAttributeNS(a2.namespaceURI, a2.name, a2.value); else fresh.setAttribute(a2.name, a2.value);
            }
            while (child.firstChild) fresh.appendChild(child.firstChild);
            node.replaceChild(fresh, child);
            child = fresh;
        }
        sanitizeCore(child, p);
    }
    /* (an element replaced by its children: the text that meets around it, one node) */
    if (replaced) {
        for (var k = node.firstChild; k; ) {
            var nx = k.nextSibling;
            if (k.nodeType === 3 && nx && nx.nodeType === 3) { k.data += nx.data; node.removeChild(nx); continue; }
            k = nx;
        }
    }
}
function sanitize(node, c) { if (c) sanitizeCore(node, prepare(c)); }

/* ---- parsing for insertion ---- */
var inertDoc = null;
function inert() { return inertDoc || (inertDoc = global.document.implementation.createHTMLDocument('')); }
/* (cfg: sanitized by it while still in the inert document, before the nodes are adopted: no image loads, no element
 * upgrades for what the sanitizer takes out; noDsd: declarative shadow roots only after sanitizing) */
function parseFragment(target, ctxEl, html, noDsd, cfg) {
    var doc = target.nodeType === 9 ? target : target.ownerDocument;
    var idoc = inert();
    var el = ctxEl && ctxEl.nodeType === 1 ? ctxEl : null;
    var ctx = el ? idoc.createElementNS(el.namespaceURI, el.localName) : idoc.createElement('body');
    if (el && el.namespaceURI === HTML && el.localName === 'html') ctx = idoc.createElement('body');
    (globalThis.__cyberTTBypass || function (f) { return f(); })(function () { ctx.innerHTML = html; });
    var src = ctx.localName === 'template' && ctx.namespaceURI === HTML ? ctx.content : ctx;
    if (cfg !== undefined) {
        var ifrag = idoc.createDocumentFragment();
        while (src.firstChild) ifrag.appendChild(src.firstChild);
        if (!noDsd) declarativeShadowRoots(ifrag);
        sanitize(ifrag, cfg);
        if (noDsd) declarativeShadowRoots(ifrag);
        src = ifrag;
    }
    var frag = doc.createDocumentFragment();
    while (src.firstChild) frag.appendChild(doc.adoptNode(src.firstChild));
    if (cfg === undefined && !noDsd) declarativeShadowRoots(frag);
    else reAdoptDeclared(frag);
    return frag;
}
/* (declarative shadow roots made in the inert document with shadowrootadoptedstylesheets: their sheets now, in the
 * document they were adopted into) */
function reAdoptDeclared(root) {
    if (typeof global.__cyberAdoptDeclared !== 'function') return;
    var K = Symbol.for('cyber.declAdopted');
    var walk = function (n) {
        for (var c = n.firstChild; c; c = c.nextSibling) {
            if (c.nodeType !== 1) continue;
            var sr = c.__shadowRoot;
            if (sr) {
                if (typeof sr[K] === 'string' && !sr.adoptedStyleSheets.length) global.__cyberAdoptDeclared(sr, sr[K]);
                walk(sr);
            }
            walk(c);
        }
    };
    walk(root);
}
/* (declarative shadow roots, HTML 13.2.6.4.7: as the parser does when a template with shadowrootmode closes, innermost
 * first; a template whose parent cannot take one stays a template) */
function declarativeShadowRoots(root) {
    var list = [];
    var walk = function (n) {
        for (var c = n.firstChild; c; c = c.nextSibling) {
            if (c.nodeType !== 1) continue;
            if (c.localName === 'template' && c.namespaceURI === HTML && c.content) walk(c.content);
            else walk(c);
            if (c.localName === 'template' && c.namespaceURI === HTML && c.hasAttribute('shadowrootmode')) list.push(c);
        }
    };
    walk(root);
    list.forEach(function (t) {
        var mode = String(t.getAttribute('shadowrootmode')).toLowerCase(), host = t.parentNode;
        if ((mode !== 'open' && mode !== 'closed') || !host || host.nodeType !== 1) return;
        if (host.shadowRoot || host.__shadowRoot) return;
        var sr;
        try {
            sr = host.attachShadow({ mode: mode, delegatesFocus: t.hasAttribute('shadowrootdelegatesfocus'),
                clonable: t.hasAttribute('shadowrootclonable'), serializable: t.hasAttribute('shadowrootserializable'),
                slotAssignment: String(t.getAttribute('shadowrootslotassignment') || '').toLowerCase() === 'manual' ? 'manual' : 'named' });
        } catch (e) { return; }
        try { Object.defineProperty(sr, '__cyber_declarative', { value: true, configurable: true, writable: true }); } catch (e) { }
        /* (shadowrootcustomelementregistry: its registry null till initialize, platform_api.js) */
        if (t.hasAttribute('shadowrootcustomelementregistry') && typeof global.__cyberShadowRegistryNull === 'function') global.__cyberShadowRegistryNull(sr);
        var c = t.content;
        while (c.firstChild) sr.appendChild(c.firstChild);
        /* (shadowrootadoptedstylesheets: its CSS modules adopted, platform_api.js) */
        if (t.hasAttribute('shadowrootadoptedstylesheets') && typeof global.__cyberAdoptDeclared === 'function')
            global.__cyberAdoptDeclared(sr, t.getAttribute('shadowrootadoptedstylesheets'));
        t.parentNode.removeChild(t);
    });
}
function runScriptsIn(nodes) {
    var list = [];
    var walk = function (n) {
        if (n.nodeType === 1 && n.localName === 'script') list.push(n);
        for (var c = n.firstChild; c; c = c.nextSibling) walk(c);
        if (n.nodeType === 1 && n.shadowRoot) walk(n.shadowRoot);
    };
    nodes.forEach(walk);
    list.forEach(function (s) {
        /* (connected or not: a disconnected one runs once it is inserted) */
        if (!s.parentNode) return;
        var n = s.ownerDocument.createElementNS(s.namespaceURI, s.localName);
        /* (the parser's script made again: its text trusted, Trusted Types [[ScriptText]]) */
        (globalThis.__cyberTTBypass || function (f) { return f(); })(function () {
            for (var i = 0; i < s.attributes.length; i++) {
                var a = s.attributes[i];
                if (a.namespaceURI) n.setAttributeNS(a.namespaceURI, a.name, a.value); else n.setAttribute(a.name, a.value);
            }
            n.textContent = s.textContent;
        });
        /* (not the parser's: an external one runs as soon as it is in, async, HTML's "force async") */
        if (n.localName === 'script' && !n.hasAttribute('async') && n.hasAttribute('src')) { try { n.async = true; } catch (e) { } }
        s.parentNode.replaceChild(n, s);
    });
}
function contextOf(node) {
    if (node.nodeType === 1) return node;
    if (node.nodeType === 11 && node.host) return node.host;
    return null;
}
function isScriptEl(n) { return n && n.nodeType === 1 && n.localName === 'script' && (n.namespaceURI === HTML || n.namespaceURI === SVG); }
function htmlString(v) {
    if (v !== null && typeof v === 'object' && global.TrustedHTML && v instanceof global.TrustedHTML) return v.toString();
    return String(v);
}
/* how: set, append, prepend (into this), before, after, replace (beside it) */
function isHtmlEl(n) { return n && n.nodeType === 1 && n.localName === 'html' && n.namespaceURI === HTML; }
function hierarchyCheck(self, how, name) {
    var beside = how === 'before' || how === 'after' || how === 'replace';
    if (how !== 'set' && isHtmlEl(beside ? self.parentNode : self))
        throw new global.DOMException("Failed to execute '" + name + "': cannot insert into the html element.", 'HierarchyRequestError');
    /* (beside a template's own child, not its contents': no context to parse in) */
    var p_ = beside ? self.parentNode : null;
    if (p_ && p_.nodeType === 1 && p_.localName === 'template' && p_.namespaceURI === HTML)
        throw new global.DOMException("Failed to execute '" + name + "': the parent is a template element.", 'HierarchyRequestError');
}
function insertHTML(self, how, html, options, safe, name) {
    var beside = how === 'before' || how === 'after' || how === 'replace';
    hierarchyCheck(self, how, name);
    var parent = beside ? self.parentNode : self;
    if (beside && !parent) return;
    /* (a template: into its contents, parsed in its context) */
    if (!beside && self.nodeType === 1 && self.localName === 'template' && self.namespaceURI === HTML && self.content) {
        var c0 = configFromOptions(options, safe, name);
        var f0 = parseFragment(self.content, self, html, c0 !== undefined, c0);
        var tc = self.content;
        if (how === 'set') { while (tc.firstChild) tc.removeChild(tc.firstChild); tc.appendChild(f0); }
        else if (how === 'append') tc.appendChild(f0);
        else tc.insertBefore(f0, tc.firstChild);
        return;
    }
    if (beside && parent.nodeType === 9) throw new global.DOMException("Failed to execute '" + name + "': the parent is a document.", 'HierarchyRequestError');
    /* (a fragment, not a shadow root: no context element to parse in) */
    if (beside && parent.nodeType === 11 && !parent.host && parent.ownerDocument && parent.ownerDocument.defaultView) throw new global.DOMException("Failed to execute '" + name + "': the parent is a document fragment.", 'HierarchyRequestError');
    var ctx = contextOf(parent);
    var c = configFromOptions(options, safe, name);
    if (safe && isScriptEl(ctx)) return;
    var mk_ = typeof global.__cyberRegMark === 'function' ? global.__cyberRegMark() : undefined;
    var frag = parseFragment(self, ctx, html, c !== undefined, c);
    if (typeof global.__cyberClaimRegistry === 'function') global.__cyberClaimRegistry(frag, parent, mk_);
    var nodes = Array.prototype.slice.call(frag.childNodes);
    if (how === 'set') { while (self.firstChild) self.removeChild(self.firstChild); self.appendChild(frag); }
    else if (how === 'append') self.appendChild(frag);
    else if (how === 'prepend') self.insertBefore(frag, self.firstChild);
    else if (how === 'before') parent.insertBefore(frag, self);
    else if (how === 'after') parent.insertBefore(frag, self.nextSibling);
    else parent.replaceChild(frag, self);
    if (!safe && options && isObj(options) && options.runScripts) runScriptsIn(nodes);
}
var EP = global.Element.prototype, SRP = global.ShadowRoot && global.ShadowRoot.prototype, CDP = global.CharacterData && global.CharacterData.prototype;
var DTP = global.DocumentType && global.DocumentType.prototype;
/* (Trusted Types for the unsafe ones: TrustedHTMLParserOptions as they are; else, enforced, the default policy's
 * createParserOptions where it has one, its createHTML where not) */
function ttUnsafe(self, how, html, options, name) {
    var tt = global.__cyberTrustedTypes;
    if (!tt) return { html: html, options: options };
    if (tt.parserOptions) {
        var bes = how === 'before' || how === 'after' || how === 'replace';
        var snk = how === 'parse' ? 'Document ' + name : (bes ? 'Node' : global.ShadowRoot && self instanceof global.ShadowRoot ? 'ShadowRoot' : 'Element') + ' ' + name;
        return tt.parserOptions(html, options, snk, how === 'parse' ? null : self);
    }
    var raw = function (h) { return tt.typeOf(h) === 'TrustedHTML' ? tt.valueOf(h) : String(h); };
    if (isObj(options) && tt.typeOf(options) === 'TrustedHTMLParserOptions') return { html: raw(html), options: tt.valueOf(options) };
    if (!tt.required()) return { html: html, options: options };
    var beside = how === 'before' || how === 'after' || how === 'replace';
    var sink = (beside ? 'Node' : global.ShadowRoot && self instanceof global.ShadowRoot ? 'ShadowRoot' : 'Element') + ' ' + name;
    var fn = tt.parserOptionsFn();
    if (fn) {
        var o = fn.call(undefined, options === undefined || options === null ? {} : options, 'TrustedHTMLParserOptions', sink);
        if (!isObj(o)) throw TE("Failed to execute '" + name + "': the default policy's createParserOptions did not return an object.");
        return { html: raw(html), options: o };
    }
    return { html: global.__cyberTTCompliant('TrustedHTML', html, sink, self), options: options };
}
function put(protos, name, how, safe) {
    var f = { f: function (html, options) {
        if (!(this instanceof global.Node)) throw TE('Illegal invocation');
        if (arguments.length < 1) throw TE("Failed to execute '" + name + "': 1 argument required, but only 0 present.");
        if (!safe) {
            var r = ttUnsafe(this, how, html, options, name);
            html = r.html; options = r.options;
        }
        insertHTML(this, how, htmlString(html), options, safe, name);
    } }.f;
    Object.defineProperty(f, 'name', { value: name });
    Object.defineProperty(f, 'length', { value: 1 });
    protos.forEach(function (P) { if (P) Object.defineProperty(P, name, { value: f, writable: true, enumerable: true, configurable: true }); });
}
[['setHTML', 'set'], ['appendHTML', 'append'], ['prependHTML', 'prepend']].forEach(function (m) {
    put([EP, SRP], m[0], m[1], true);
    put([EP, SRP], m[0] + 'Unsafe', m[1], false);
});
[['beforeHTML', 'before'], ['afterHTML', 'after'], ['replaceWithHTML', 'replace']].forEach(function (m) {
    put([EP, CDP], m[0], m[1], true);
    put([EP, CDP], m[0] + 'Unsafe', m[1], false);
});
/* (the streaming ones: a WritableStream of markup; what has come so far is parsed and in place after each write) */
function streamHTML(self, how, options, safe, name) {
    var beside = how === 'before' || how === 'after' || how === 'replace';
    hierarchyCheck(self, how, name);
    var parent = beside ? self.parentNode : self;
    /* (a shadow root or a template's contents may be the parent; a document or another fragment not) */
    if (beside && parent && (parent.nodeType === 9 || (parent.nodeType === 11 && !parent.host && parent.ownerDocument && parent.ownerDocument.defaultView)))
        throw new global.DOMException("Failed to execute '" + name + "': the parent is a " + (parent.nodeType === 9 ? 'document' : 'document fragment') + '.', 'HierarchyRequestError');
    if (parent && isScriptEl(contextOf(parent)))
        throw new global.DOMException("Failed to execute '" + name + "': cannot stream into a script element.", 'NotSupportedError');
    var c = configFromOptions(options, safe, name);
    var tmpl = !beside && self.nodeType === 1 && self.localName === 'template' && self.namespaceURI === HTML && self.content ? self : null;
    var runScripts = !safe && options && isObj(options) && !!options.runScripts;
    var ref;
    if (how === 'set') { while (self.firstChild) self.removeChild(self.firstChild); ref = null; }
    else if (how === 'append') ref = null;
    else if (how === 'prepend') ref = self.firstChild;
    else if (how === 'before') ref = self;
    else if (how === 'after') ref = self.nextSibling;
    else { ref = self.nextSibling; if (parent) parent.removeChild(self); }
    var ctx = parent ? contextOf(parent) : null;
    if (tmpl) { parent = tmpl.content; ctx = tmpl; if (how === 'set') while (parent.firstChild) parent.removeChild(parent.firstChild); ref = how === 'prepend' ? parent.firstChild : null; }
    var buffer = '', placed = [], done = false;
    /* (each write: the markup so far parsed again, and what it adds over the last parse merged into the nodes in place,
     * as the parser grows its tree; new nodes go in at the insertion point, text after text joins it) */
    var textOf = typeof WeakMap === 'function' ? new WeakMap() : null;
    var same = function (l, n) {
        return l.nodeType === n.nodeType && (l.nodeType !== 1 || (l.localName === n.localName && l.namespaceURI === n.namespaceURI));
    };
    var grow = function (l, d) {
        var last = textOf && textOf.has(l) ? textOf.get(l) : l.data;
        if (d !== last) {
            if (d.indexOf(last) === 0) l.appendData(d.slice(last.length));
            else l.replaceData(Math.max(0, l.data.length - last.length), last.length, d);
        }
        if (textOf) textOf.set(l, d);
    };
    var kids = function (n) { return Array.prototype.slice.call((n.localName === 'template' && n.content ? n.content : n).childNodes); };
    var merge = function (lp, lives, news, before) {
        var out = [];
        for (var i = 0; i < news.length; i++) {
            var n = news[i], l = lives[i];
            if (l && l.parentNode === lp && same(l, n)) {
                if (n.nodeType === 3) grow(l, n.data);
                else if (n.nodeType === 8) { if (l.data !== n.data) l.data = n.data; }
                else if (n.nodeType === 1) merge(l.localName === 'template' && l.content ? l.content : l, kids(l), kids(n), null);
                out.push(l);
                continue;
            }
            var at = before && before.parentNode === lp ? before : null;
            var prev = at ? at.previousSibling : lp.lastChild;
            if (n.nodeType === 3 && prev && prev.nodeType === 3 && out.indexOf(prev) < 0) {
                prev.appendData(n.data);
                if (textOf) textOf.set(prev, n.data);
                out.push(prev);
                continue;
            }
            lp.insertBefore(n, at);
            out.push(n);
        }
        return out;
    };
    var render = function () {
        if (!parent || (safe && isScriptEl(ctx))) return;
        /* (its declarative shadow roots after sanitizing: a template whose shadowrootmode went stays a template) */
        var mk_ = typeof global.__cyberRegMark === 'function' ? global.__cyberRegMark() : undefined;
        var frag = parseFragment(parent, ctx, buffer, true, c);
        if (typeof global.__cyberClaimRegistry === 'function') global.__cyberClaimRegistry(frag, parent, mk_);
        placed = merge(parent, placed, Array.prototype.slice.call(frag.childNodes), ref);
    };
    return new global.WritableStream({
        write: function (chunk) {
            if (done) return;
            if (typeof chunk === 'symbol') throw TE("Failed to write to '" + name + "': a Symbol cannot be converted to a string.");
            var s0 = htmlString(chunk);
            /* (the insertion point gone from the parent: nothing more can go in) */
            if (ref && ref.parentNode !== parent)
                throw new global.DOMException("Failed to write to '" + name + "': the reference node is no longer a child of the parent.", 'HierarchyRequestError');
            buffer += s0;
            render();
        },
        close: function () { done = true; if (runScripts) runScriptsIn(placed); },
        abort: function () { done = true; }
    });
}
function putStream(protos, name, how, safe) {
    var f = { f: function (options) {
        if (!(this instanceof global.Node)) throw TE('Illegal invocation');
        var tt = global.__cyberTrustedTypes;
        if (!safe && tt && tt.streamOptions) {
            var bes = how === 'before' || how === 'after' || how === 'replace';
            options = tt.streamOptions(options, (bes ? 'Node' : global.ShadowRoot && this instanceof global.ShadowRoot ? 'ShadowRoot' : 'Element') + ' ' + name);
        }
        return streamHTML(this, how, options, safe, name);
    } }.f;
    Object.defineProperty(f, 'name', { value: name });
    Object.defineProperty(f, 'length', { value: 0 });
    protos.forEach(function (P) { if (P) Object.defineProperty(P, name, { value: f, writable: true, enumerable: true, configurable: true }); });
}
[['streamHTML', 'set'], ['streamAppendHTML', 'append'], ['streamPrependHTML', 'prepend']].forEach(function (m) {
    putStream([EP, SRP], m[0], m[1], true);
    putStream([EP, SRP], m[0] + 'Unsafe', m[1], false);
});
[['streamBeforeHTML', 'before'], ['streamAfterHTML', 'after'], ['streamReplaceWithHTML', 'replace']].forEach(function (m) {
    putStream([EP, CDP], m[0], m[1], true);
    putStream([EP, CDP], m[0] + 'Unsafe', m[1], false);
});
/* (Document.parseHTML / parseHTMLUnsafe: a new document from the markup, sanitized) */
function parseDocument(html, options, safe, name) {
    var c = configFromOptions(options, safe, name);
    var d = (global.__cyberParseDoc || function (s_, t_) { return new global.DOMParser().parseFromString(s_, t_); })(html, 'text/html');
    /* (its URL about:blank, not the parser's document's) */
    try { Object.defineProperty(d, '__cyber_url', { value: 'about:blank', configurable: true }); } catch (e) { }
    sanitize(d, c);
    return d;
}
if (global.Document) {
    Object.defineProperty(global.Document, 'parseHTML', { configurable: true, enumerable: true, writable: true, value: { parseHTML: function (html, options) {
        if (arguments.length < 1) throw TE("Failed to execute 'parseHTML' on 'Document': 1 argument required, but only 0 present.");
        return parseDocument(htmlString(html), options, true, 'parseHTML');
    } }.parseHTML });
    Object.defineProperty(global.Document, 'parseHTMLUnsafe', { configurable: true, enumerable: true, writable: true, value: { parseHTMLUnsafe: function (html, options) {
        if (arguments.length < 1) throw TE("Failed to execute 'parseHTMLUnsafe' on 'Document': 1 argument required, but only 0 present.");
        var tr = ttUnsafe(null, 'parse', html, options, 'parseHTMLUnsafe');
        return parseDocument(htmlString(tr.html), tr.options, false, 'parseHTMLUnsafe');
    } }.parseHTMLUnsafe });
}
})
