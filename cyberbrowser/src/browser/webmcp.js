/*
 * webmcp.js - WebMCP's imperative API (webmachinelearning.github.io/webmcp): document.modelContext (ModelContext) with
 * registerTool / getTools / executeTool, toolchange / toolactivated / toolcancel events, ToolActivatedEvent and
 * ToolCancelEvent.  The tools are the heap's (__cyberShared.mcp): a document sees its own origin's tools and those
 * exposed to its origin, from documents still active.  Windows only, secure contexts only.  Installed by
 * platform_api_install (fn(global, window)).
 */
(function (global, win) {
'use strict';
if (!win || typeof global.ModelContext === 'function' || !global.Document || typeof global.EventTarget !== 'function') return;
var P = Promise, ET = global.EventTarget;
function TE(m) { return new TypeError(m); }
function isObj(x) { return x !== null && (typeof x === 'object' || typeof x === 'function'); }
function iface(name, C, parent) {
    Object.defineProperty(C, 'name', { value: name, configurable: true });
    C.prototype = Object.create(parent.prototype);
    Object.setPrototypeOf(C, parent);
    Object.defineProperty(C.prototype, 'constructor', { value: C, writable: true, configurable: true });
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
    Object.defineProperty(C, 'prototype', { writable: false, enumerable: false, configurable: false });
    Object.defineProperty(global, name, { value: C, writable: true, configurable: true });
    if (global.__cyberSecureOnly) global.__cyberSecureOnly.push(name);
}
function method(o, k, len, f) {
    Object.defineProperty(f, 'name', { value: k });
    Object.defineProperty(f, 'length', { value: len });
    Object.defineProperty(o, k, { value: f, writable: true, enumerable: true, configurable: true });
}
var dispatchTrusted = function (t, e) { return typeof global.__cyberDispatchTrusted === 'function' ? global.__cyberDispatchTrusted(t, e) : t.dispatchEvent(e); };

/* ================================================================ events */
function toolEvent(name) {
    var D = new WeakMap();
    var C = function (type, init) {
        if (!new.target) throw TE("Failed to construct '" + name + "': Please use the 'new' operator");
        if (arguments.length < 1) throw TE("Failed to construct '" + name + "': 1 argument required, but only 0 present.");
        var self = Reflect.construct(global.Event, [type, init], new.target);
        D.set(self, init && init.toolName !== undefined ? String(init.toolName) : '');
        return self;
    };
    iface(name, C, global.Event);
    Object.defineProperty(C, 'length', { value: 1 });
    var g = function () { if (!D.has(this)) throw TE('Illegal invocation'); return D.get(this); };
    Object.defineProperty(g, 'name', { value: 'get toolName' });
    Object.defineProperty(C.prototype, 'toolName', { get: g, enumerable: true, configurable: true });
    return C;
}
var ToolActivatedEvent = toolEvent('ToolActivatedEvent'), ToolCancelEvent = toolEvent('ToolCancelEvent');

/* ================================================================ the registry */
var SH = global.__cyberShared && typeof global.__cyberShared === 'object' ? global.__cyberShared : {};
var reg = function () { return SH.mcp || (SH.mcp = { tools: [], contexts: [] }); };
var S = new WeakMap();
function st(o) { var s = S.get(o); if (!s) throw TE('Illegal invocation'); return s; }
var originOf = function (d) { try { return String(d.defaultView.location.origin); } catch (e) { return 'null'; } };
var activeDoc = function (d) { try { return !!d && !!d.defaultView && d.defaultView.document === d; } catch (e) { return false; } };
var inactive = function (s) { return P.reject(new (s.DOMEx || global.DOMException)('The document is not fully active.', 'InvalidStateError')); };
var visibleTo = function (t, origin) {
    if (!activeDoc(t.doc)) return false;
    if (t.origin === origin) return true;
    return !!t.exposedTo && (t.exposedTo.indexOf(origin) >= 0 || t.exposedTo.indexOf('*') >= 0);
};
/* (every live context that sees the tool: its toolchange, before the promise of the change settles) */
var notify = function (t) {
    var r = reg();
    r.contexts = r.contexts.filter(function (c) { var s = S.get(c) || (c && c.__mcpState); return s && activeDoc(s.doc); });
    r.contexts.forEach(function (c) {
        var s = c.__mcpState;
        if (!s || !visibleTo(t, originOf(s.doc)) && !(t.doc === s.doc)) return;
        try { var E = s.doc.defaultView.Event; dispatchTrusted(c, new E('toolchange')); } catch (e) { }
    });
};
var unregister = function (t) {
    var r = reg(), i = r.tools.indexOf(t);
    if (i < 0) return false;
    r.tools.splice(i, 1);
    notify(t);
    return true;
};

/* ================================================================ ModelContext */
var ModelContext = function () { throw TE("Failed to construct 'ModelContext': Illegal constructor"); };
iface('ModelContext', ModelContext, ET);
var MP = ModelContext.prototype;
var NAME_RE = /^[A-Za-z0-9_.-]{1,128}$/;
method(MP, 'registerTool', 1, function registerTool(tool, options) {
    var s;
    try { s = st(this); } catch (e) { return P.reject(e); }
    try {
        if (arguments.length < 1) throw TE("Failed to execute 'registerTool' on 'ModelContext': 1 argument required, but only 0 present.");
        if (!isObj(tool)) throw TE("Failed to execute 'registerTool' on 'ModelContext': The provided value is not of type 'ModelContextTool'.");
        var annotations = tool.annotations, description = tool.description, execute = tool.execute, inputSchema = tool.inputSchema, name = tool.name, title = tool.title;
        if (annotations !== undefined && annotations !== null && !isObj(annotations)) throw TE("Failed to read the 'annotations' property: The provided value is not of type 'ToolAnnotations'.");
        var ann = annotations ? { readOnlyHint: !!annotations.readOnlyHint, untrustedContentHint: !!annotations.untrustedContentHint,
                                  consequentialHint: !!annotations.consequentialHint, debugging: !!annotations.debugging } : undefined;
        if (description === undefined) throw TE("Failed to read the 'description' property from 'ModelContextTool': Required member is undefined.");
        description = String(description);
        if (execute === undefined) throw TE("Failed to read the 'execute' property from 'ModelContextTool': Required member is undefined.");
        if (typeof execute !== 'function') throw TE("Failed to read the 'execute' property from 'ModelContextTool': The provided value is not a function.");
        if (inputSchema !== undefined && !isObj(inputSchema)) throw TE("Failed to read the 'inputSchema' property from 'ModelContextTool': The provided value is not an object.");
        if (name === undefined) throw TE("Failed to read the 'name' property from 'ModelContextTool': Required member is undefined.");
        name = String(name);
        if (title !== undefined) title = String(title);
        var o = options === undefined || options === null ? {} : options;
        if (!isObj(o)) throw TE("Failed to execute 'registerTool' on 'ModelContext': The provided value is not of type 'ModelContextRegisterToolOptions'.");
        var exposedTo = o.exposedTo, signal = o.signal;
        if (exposedTo !== undefined) {
            if (!isObj(exposedTo) || typeof exposedTo[Symbol.iterator] !== 'function') throw TE("Failed to read the 'exposedTo' property: The provided value cannot be converted to a sequence.");
            exposedTo = Array.from(exposedTo, String);
        }
        if (signal !== undefined && !(signal instanceof global.AbortSignal)) throw TE("Failed to read the 'signal' property: The provided value is not of type 'AbortSignal'.");
        if (!activeDoc(s.doc)) return inactive(s);
        /* (the schema: JSON text, before the signal is looked at) */
        var schemaText;
        if (inputSchema !== undefined) {
            schemaText = JSON.stringify(inputSchema);
            if (typeof schemaText !== 'string') throw TE("Failed to execute 'registerTool' on 'ModelContext': The inputSchema could not be serialized.");
        }
        if (exposedTo) {
            exposedTo = exposedTo.map(function (u) {
                if (u === '*') return u;
                var x;
                try { x = new global.URL(u); } catch (e) { throw TE("Failed to execute 'registerTool': '" + u + "' is not a valid origin."); }
                if (x.origin === 'null') throw TE("Failed to execute 'registerTool': '" + u + "' is not a valid origin.");
                return x.origin;
            });
        }
        if (signal && signal.aborted) return P.reject(signal.reason);
        if (!NAME_RE.test(name)) throw new (s.DOMEx || global.DOMException)("Failed to execute 'registerTool' on 'ModelContext': The tool name '" + name + "' is invalid.", 'InvalidStateError');
        var r = reg();
        if (r.tools.some(function (t) { return t.doc === s.doc && t.name === name; }))
            throw new (s.DOMEx || global.DOMException)("Failed to execute 'registerTool' on 'ModelContext': A tool named '" + name + "' is already registered.", 'InvalidStateError');
        var t = { name: name, title: title, description: description, schema: schemaText, annotations: ann, execute: execute,
                  exposedTo: exposedTo || null, doc: s.doc, win: s.doc.defaultView, origin: originOf(s.doc), ctx: this, seq: ++r.seq || (r.seq = 1) };
        r.tools.push(t);
        var settle = { done: false };
        var p = new P(function (res, rej) { settle.res = res; settle.rej = rej; });
        if (signal) signal.addEventListener('abort', function () {
            if (unregister(t) && !settle.done) { settle.done = true; settle.rej(signal.reason); }
        });
        notify(t);
        /* (resolved a task later: an abort meanwhile rejects it) */
        global.setTimeout(function () { if (!settle.done) { settle.done = true; settle.res(undefined); } }, 0);
        return p;
    } catch (e) { return P.reject(e); }
});
method(MP, 'getTools', 0, function getTools(options) {
    var s;
    try { s = st(this); } catch (e) { return P.reject(e); }
    try {
        var o = options === undefined || options === null ? {} : options;
        if (!isObj(o)) throw TE("Failed to execute 'getTools' on 'ModelContext': The provided value is not of type 'ModelContextGetToolOptions'.");
        var from = o.fromOrigins;
        if (from !== undefined) {
            if (!isObj(from) || typeof from[Symbol.iterator] !== 'function') throw TE("Failed to read the 'fromOrigins' property: The provided value cannot be converted to a sequence.");
            from = Array.from(from, function (u) { try { return new global.URL(String(u)).origin; } catch (e) { throw TE("Failed to execute 'getTools': '" + u + "' is not a valid origin."); } });
        }
        if (!activeDoc(s.doc)) return inactive(s);
        var me = originOf(s.doc);
        var list = reg().tools.filter(function (t) { return visibleTo(t, me) && (!from || from.indexOf(t.origin) >= 0); });
        list.sort(function (a, b) { return a.name < b.name ? -1 : a.name > b.name ? 1 : a.seq - b.seq; });
        var O = s.doc.defaultView.Object;
        return P.resolve(list.map(function (t) {
            var d = new O();
            d.name = t.name;
            if (t.title !== undefined) d.title = t.title;
            d.description = t.description;
            if (t.schema !== undefined) { try { d.inputSchema = s.doc.defaultView.JSON.parse(t.schema); } catch (e) { } }
            d.window = t.win;
            d.origin = t.origin;
            if (t.annotations) { var a = new O(); for (var k in t.annotations) a[k] = t.annotations[k]; d.annotations = a; }
            return d;
        }));
    } catch (e) { return P.reject(e); }
});
method(MP, 'executeTool', 1, function executeTool(tool, inputObject, options) {
    var s;
    try { s = st(this); } catch (e) { return P.reject(e); }
    try {
        if (arguments.length < 1) throw TE("Failed to execute 'executeTool' on 'ModelContext': 1 argument required, but only 0 present.");
        if (!isObj(tool)) throw TE("Failed to execute 'executeTool' on 'ModelContext': The provided value is not of type 'RegisteredTool'.");
        var tdesc = tool.description, torigin = tool.origin, tname = tool.name, twin = tool.window;
        if (tdesc === undefined) throw TE("Failed to read the 'description' property from 'RegisteredTool': Required member is undefined.");
        if (tname === undefined) throw TE("Failed to read the 'name' property from 'RegisteredTool': Required member is undefined.");
        if (torigin === undefined) throw TE("Failed to read the 'origin' property from 'RegisteredTool': Required member is undefined.");
        if (twin === undefined) throw TE("Failed to read the 'window' property from 'RegisteredTool': Required member is undefined.");
        if (inputObject !== undefined && inputObject !== null && !isObj(inputObject)) throw TE("Failed to execute 'executeTool' on 'ModelContext': parameter 2 is not of type 'object'.");
        var o = options === undefined || options === null ? {} : options;
        if (!isObj(o)) throw TE("Failed to execute 'executeTool' on 'ModelContext': The provided value is not of type 'ModelContextExecuteToolOptions'.");
        var signal = o.signal;
        if (signal !== undefined && !(signal instanceof global.AbortSignal)) throw TE("Failed to read the 'signal' property: The provided value is not of type 'AbortSignal'.");
        if (!activeDoc(s.doc)) return inactive(s);
        if (signal && signal.aborted) return P.reject(signal.reason);
        var me = originOf(s.doc);
        tname = String(tname); torigin = String(torigin);
        var t = null;
        reg().tools.forEach(function (x) { if (!t && x.name === tname && x.origin === torigin && (x.win === twin || twin === null) && visibleTo(x, me)) t = x; });
        if (!t) return P.reject(new (s.DOMEx || global.DOMException)("Failed to execute 'executeTool' on 'ModelContext': No such tool.", 'NotFoundError'));
        var owner = t.ctx, ow = t.doc.defaultView;
        var ac = new ow.AbortController();
        var done = false;
        return new P(function (res, rej) {
            var cancel = function (reason) {
                if (done) return;
                done = true;
                try { ac.abort(reason); } catch (e) { }
                dispatchTrusted(owner, new ow.ToolCancelEvent('toolcancel', { toolName: t.name }));
                rej(reason);
            };
            if (signal) signal.addEventListener('abort', function () { cancel(signal.reason); });
            dispatchTrusted(owner, new ow.ToolActivatedEvent('toolactivated', { toolName: t.name }));
            if (done) return;
            var input = inputObject === undefined || inputObject === null ? new ow.Object() : inputObject;
            var opts = new ow.Object();
            opts.signal = ac.signal;
            var r;
            try { r = t.execute.call(undefined, input, opts); } catch (e) { if (!done) { done = true; rej(new (s.DOMEx || global.DOMException)('The tool failed: ' + (e && e.message || e), 'OperationError')); } return; }
            P.resolve(r).then(function (v) {
                if (done) return;
                done = true;
                if (typeof v === 'string') { res(v); return; }
                var j;
                try { j = JSON.stringify(v); } catch (e) { rej(new (s.DOMEx || global.DOMException)('The tool failed: ' + (e && e.message || e), 'OperationError')); return; }
                res(j === undefined ? String(v) : j);
            }, function (e) { if (!done) { done = true; rej(new (s.DOMEx || global.DOMException)('The tool failed: ' + (e && e.message || e), 'OperationError')); } });
        });
    } catch (e) { return P.reject(e); }
});
['toolchange', 'toolactivated', 'toolcancel'].forEach(function (type) {
    var key = Symbol('on' + type);
    var g = function () { st(this); return this[key] || null; };
    var sfn = function (f) {
        st(this);
        var old = this[key];
        if (old && old.__mcpL) this.removeEventListener(type, old.__mcpL);
        if (typeof f === 'function' || (isObj(f))) {
            var self = this, l = function (e) { return typeof f === 'function' ? f.call(self, e) : undefined; };
            try { Object.defineProperty(f, '__mcpL', { value: l, configurable: true }); } catch (e) { }
            this[key] = f;
            this.addEventListener(type, l);
        } else this[key] = null;
    };
    Object.defineProperty(g, 'name', { value: 'get on' + type });
    Object.defineProperty(sfn, 'name', { value: 'set on' + type });
    Object.defineProperty(MP, 'on' + type, { get: g, set: sfn, enumerable: true, configurable: true });
});

/* ---- document.modelContext ---- */
var BY = new WeakMap();
var gmc = function () {
    if (!(this instanceof global.Document)) throw TE('Illegal invocation');
    var c = BY.get(this);
    if (c) return c;
    c = new ET();
    Object.setPrototypeOf(c, MP);
    var stt = { doc: this, DOMEx: global.DOMException };
    S.set(c, stt);
    Object.defineProperty(c, '__mcpState', { value: stt });
    BY.set(this, c);
    reg().contexts.push(c);
    return c;
};
Object.defineProperty(gmc, 'name', { value: 'get modelContext' });
Object.defineProperty(global.Document.prototype, 'modelContext', { get: gmc, enumerable: true, configurable: true });
if (global.__cyberSecureOnly) global.__cyberSecureOnly.push([global.Document.prototype, 'modelContext']);
})(typeof globalThis !== 'undefined' ? globalThis : this, typeof window !== 'undefined' ? window : undefined);
