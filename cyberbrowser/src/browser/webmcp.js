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
var originOf = function (d) { try { var w = d.defaultView; return String(typeof w.origin === 'string' ? w.origin : w.location.origin); } catch (e) { return 'null'; } };
/* (a removed iframe's document is no longer fully active) */
var activeDoc = function (d) { try { var w = d && d.defaultView; if (!w || w.document !== d) return false; var fe = null; try { fe = w.frameElement; } catch (e) { } if (!fe) return true; if (!fe.isConnected) return false; var cd = null; try { cd = fe.contentDocument; } catch (e) { } return !cd || cd === d; } catch (e) { return false; } };
var inactive = function (s) { return P.reject(new (s.DOMEx || global.DOMException)('The document is not fully active.', 'InvalidStateError')); };
var visibleTo = function (t, origin) {
    if (!activeDoc(t.doc)) return false;
    /* (a document navigated in place, the initial about:blank one: its tools went with it) */
    if (t.url !== undefined) { try { if (String(t.doc.URL) !== t.url) return false; } catch (e) { return false; } }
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
        if (signal && signal.aborted) return P.reject(signal.reason);
        /* (each a potentially trustworthy origin: https, or http on a loopback host; else the promise rejects with a
         * SecurityError, after the signal was looked at) */
        if (exposedTo) {
            var bad = null;
            exposedTo = exposedTo.map(function (u) {
                var x = null;
                try { x = new global.URL(u); } catch (e) { x = null; }
                var ok = x && x.origin !== 'null' && (x.protocol === 'https:' || (x.protocol === 'http:' && /^(localhost|127\.\d+\.\d+\.\d+|\[::1\])$|\.localhost$/.test(x.hostname)));
                if (!ok && bad === null) bad = u;
                return ok ? x.origin : null;
            });
            if (bad !== null) return P.reject(new (s.DOMEx || global.DOMException)("Failed to execute 'registerTool' on 'ModelContext': '" + bad + "' is not a potentially trustworthy origin.", 'SecurityError'));
        }
        if (!NAME_RE.test(name)) throw new (s.DOMEx || global.DOMException)("Failed to execute 'registerTool' on 'ModelContext': The tool name '" + name + "' is invalid.", 'InvalidStateError');
        var r = reg();
        if (r.tools.some(function (t) { return t.doc === s.doc && t.name === name; }))
            throw new (s.DOMEx || global.DOMException)("Failed to execute 'registerTool' on 'ModelContext': A tool named '" + name + "' is already registered.", 'InvalidStateError');
        var t = { name: name, title: title, description: description, schema: schemaText, annotations: ann, execute: execute,
                  exposedTo: exposedTo || null, doc: s.doc, win: s.doc.defaultView, origin: originOf(s.doc), ctx: this, seq: ++r.seq || (r.seq = 1),
                  url: String(s.doc.URL) };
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
        syncTree(s.doc);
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
        syncTree(s.doc);
        var me = originOf(s.doc);
        tname = String(tname); torigin = String(torigin);
        var t = null;
        reg().tools.forEach(function (x) { if (!t && x.name === tname && x.origin === torigin && (x.win === twin || twin === null) && visibleTo(x, me)) t = x; });
        if (!t) return P.reject(new (s.DOMEx || global.DOMException)("Failed to execute 'executeTool' on 'ModelContext': No such tool.", 'NotFoundError'));
        if (t.decl) return execDecl(s, t, inputObject, signal);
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
    /* (the event system calls an object's on<type> itself, dom_events.js handlerProp: the value only kept here) */
    var sfn = function (f) {
        st(this);
        this[key] = typeof f === 'function' || isObj(f) ? f : null;
    };
    Object.defineProperty(g, 'name', { value: 'get on' + type });
    Object.defineProperty(sfn, 'name', { value: 'set on' + type });
    Object.defineProperty(MP, 'on' + type, { get: g, set: sfn, enumerable: true, configurable: true });
});

/* ================================================================ declarative tools: forms
 * (a <form toolname tooldescription>: a tool of its document, its controls the input schema; worked out again
 * whenever tools are asked for (getTools, executeTool), so a removed form is gone at once, and on any mutation of a
 * document once seen, a change there one toolchange) */
var DECL = new WeakMap(), OBSERVED = new WeakSet(), EXEC = new WeakMap(), EVX = new WeakMap();
var winOf = function (d) { try { return d.defaultView || null; } catch (e) { return null; } };
var scriptsOff = function (d) {
    try {
        var fe = d.defaultView.frameElement;
        if (!fe) return false;
        var sb = fe.getAttribute('sandbox');
        return sb !== null && !/(^|\s)allow-scripts(\s|$)/i.test(sb);
    } catch (e) { return false; }
};
var controlsOf = function (form) { var out = [], els = form.elements; for (var i = 0; els && i < els.length; i++) out.push(els[i]); return out; };
var kindOf = function (c) {
    var ln = c.localName;
    if (ln === 'textarea') return 'text';
    if (ln === 'select') return c.multiple ? 'multi' : 'select';
    if (ln !== 'input') return null;
    var ty = String(c.type || 'text').toLowerCase();
    if (/^(submit|reset|button|image|file|hidden)$/.test(ty)) return null;
    if (ty === 'checkbox') return 'bool';
    if (ty === 'radio') return 'radio';
    if (ty === 'number' || ty === 'range') return 'number';
    return 'text';
};
var schemaOf = function (form) {
    var props = {}, order = [], req = [];
    controlsOf(form).forEach(function (c) {
        var name = c.getAttribute('name'), k = kindOf(c);
        if (!name || !k) return;
        var pd = c.getAttribute('toolparamdescription'), p = props[name];
        if (!p) { p = props[name] = { k: k, enumv: [], desc: pd }; order.push(name); }
        else if (pd !== null && p.desc === null) p.desc = pd;
        if (k === 'radio') p.enumv.push(String(c.value));
        if (k === 'select' || k === 'multi') for (var i = 0; i < c.options.length; i++) p.enumv.push(String(c.options[i].value));
        if (c.required && req.indexOf(name) < 0) req.push(name);
    });
    var out = { type: 'object', properties: {}, required: req };
    order.forEach(function (n) {
        var p = props[n], o;
        if (p.k === 'bool') o = { type: 'boolean' };
        else if (p.k === 'number') o = { type: 'number', multipleOf: 1 };
        else if (p.k === 'radio' || p.k === 'select') o = { type: 'string', enum: p.enumv };
        else if (p.k === 'multi') o = { type: 'array', items: { type: 'string', enum: p.enumv } };
        else o = { type: 'string' };
        if (p.desc !== null && p.desc !== undefined) o.description = p.desc;
        out.properties[n] = o;
    });
    return JSON.stringify(out);
};
var formState = function (f) {
    var n = f.getAttribute('toolname'), d = f.getAttribute('tooldescription');
    if (!n || d === null) return null;
    var ti = f.getAttribute('tooltitle');
    return { name: n, description: d, title: ti === null ? '' : ti, auto: f.hasAttribute('toolautosubmit'), schema: schemaOf(f) };
};
var nameTaken = function (doc, name, except) { return reg().tools.some(function (t) { return t.doc === doc && t.name === name && t !== except; }); };
var dropTool = function (t) { var r = reg(), i = r.tools.indexOf(t); if (i >= 0) r.tools.splice(i, 1); };
/* (a document's forms against its tools: what changed pushed onto changed; retry, rejected forms to try again) */
var syncDoc = function (doc, changed, retry) {
    var w = winOf(doc);
    if (!w || !activeDoc(doc) || scriptsOff(doc)) return;
    observe(doc);
    var r = reg();
    r.tools.slice().forEach(function (t) {
        if (!t.decl || t.doc !== doc) return;
        var f = t.form, ns = f.isConnected && f.ownerDocument === doc ? formState(f) : null;
        if (!ns) { dropTool(t); DECL.delete(f); changed.push(t); abortPaused(f); return; }
        if (ns.name !== t.name && nameTaken(doc, ns.name, t)) { dropTool(t); DECL.set(f, { rejected: true }); changed.push(t); abortPaused(f); return; }
        if (ns.name !== t.name || ns.description !== t.description || ns.title !== t.title || ns.auto !== t.auto || ns.schema !== t.schema) {
            t.name = ns.name; t.description = ns.description; t.title = ns.title; t.auto = ns.auto; t.schema = ns.schema;
            changed.push(t);
        }
    });
    var forms = doc.querySelectorAll('form');
    for (var i = 0; i < forms.length; i++) {
        var f = forms[i], e = DECL.get(f);
        if (e && e.tool) {
            if (r.tools.indexOf(e.tool) >= 0 && e.tool.doc === doc) continue;
            if (r.tools.indexOf(e.tool) >= 0) { dropTool(e.tool); changed.push(e.tool); }
        } else if (e && e.rejected && !(retry && retry.indexOf(f) >= 0)) continue;
        var ns = formState(f);
        if (!ns) { DECL.delete(f); continue; }
        if (nameTaken(doc, ns.name, null)) { DECL.set(f, { rejected: true }); continue; }
        var t = { decl: true, form: f, name: ns.name, title: ns.title, description: ns.description, schema: ns.schema, auto: ns.auto,
                  exposedTo: null, doc: doc, win: w, origin: originOf(doc), ctx: doc.modelContext, seq: ++r.seq || (r.seq = 1) };
        r.tools.push(t);
        DECL.set(f, { tool: t });
        changed.push(t);
    }
};
/* (one toolchange per context that sees any of what changed) */
var notifyMany = function (list) {
    if (!list.length) return;
    var r = reg();
    r.contexts.forEach(function (c) {
        var s = c.__mcpState;
        if (!s || !activeDoc(s.doc)) return;
        var me = originOf(s.doc);
        if (!list.some(function (t) { return t.doc === s.doc || t.origin === me; })) return;
        try { dispatchTrusted(c, new s.doc.defaultView.Event('toolchange')); } catch (e) { }
    });
};
var observe = function (doc) {
    if (OBSERVED.has(doc)) return;
    var w = winOf(doc), MO = w && w.MutationObserver;
    if (typeof MO !== 'function') return;
    OBSERVED.add(doc);
    new MO(function (recs) {
        var retry = [];
        recs.forEach(function (rc) {
            for (var n = rc.target; n; n = n.parentNode) if (n.localName === 'form') { var e = DECL.get(n); if (e && e.rejected) retry.push(n); break; }
        });
        var ch = [];
        syncDoc(doc, ch, retry);
        notifyMany(ch);
    }).observe(doc, { subtree: true, childList: true, attributes: true, characterData: false });
};
var syncTree = function (fromDoc) {
    var ch = [], seen = [];
    var walk = function (w) {
        if (!w || seen.indexOf(w) >= 0) return;
        seen.push(w);
        try { syncDoc(w.document, ch); } catch (e) { }
        var n = 0;
        try { n = w.frames.length; } catch (e) { }
        for (var i = 0; i < n; i++) { try { walk(w.frames[i]); } catch (e) { } }
    };
    var top = null;
    try { top = fromDoc.defaultView.top; } catch (e) { }
    walk(top || winOf(fromDoc));
    notifyMany(ch);
};
/* (a paused execution, its form gone or no longer a tool: aborted, toolcancel after) */
var abortPaused = function (f) { var ex = EXEC.get(f); if (ex && ex.paused && !ex.done) ex.abort(); };
/* SubmitEvent's agentInvoked and respondWith: the submit of a form a tool's execution submits */
var SE = global.SubmitEvent;
if (typeof SE === 'function' && SE.prototype && !('agentInvoked' in SE.prototype)) {
    var ag = function () { if (!(this instanceof SE)) throw TE('Illegal invocation'); return EVX.has(this); };
    Object.defineProperty(ag, 'name', { value: 'get agentInvoked' });
    Object.defineProperty(SE.prototype, 'agentInvoked', { get: ag, enumerable: true, configurable: true });
    method(SE.prototype, 'respondWith', 1, function respondWith(p) {
        if (!(this instanceof SE)) throw TE('Illegal invocation');
        var ex = EVX.get(this);
        if (!ex || !ex.inDispatch || !this.defaultPrevented || ex.respP)
            throw new global.DOMException("Failed to execute 'respondWith' on 'SubmitEvent': The event is not an agent's submit whose default was prevented.", 'InvalidStateError');
        ex.respP = P.resolve(p);
        ex.respP.catch(function () { });
    });
}
var submitWrapped = false;
var wrapSubmit = function () {
    if (submitWrapped) return;
    submitWrapped = true;
    var FP = global.HTMLFormElement && global.HTMLFormElement.prototype, sub = FP && FP.submit;
    if (typeof sub !== 'function') return;
    method(FP, 'submit', 0, function submit() { var ex = EXEC.get(this); if (ex && ex.inDispatch) ex.formSubmitted = true; return sub.apply(this, arguments); });
};
var submitButtonOf = function (f) {
    var els = controlsOf(f);
    for (var i = 0; i < els.length; i++) {
        var c = els[i], ty = String(c.type || '').toLowerCase();
        if ((c.localName === 'button' && ty === 'submit') || (c.localName === 'input' && (ty === 'submit' || ty === 'image'))) return c;
    }
    return null;
};
var boolOf = function (v) { return v === true || v === 1 || v === '1' || v === 'true' || v === 'on'; };
var execDecl = function (s, t, inputObject, signal) {
    var DX = function (m, n) { return new (s.DOMEx || global.DOMException)(m, n); };
    var f = t.form, doc = t.doc, ow = doc.defaultView;
    if (t.origin === 'null') return P.reject(DX("Failed to execute 'executeTool' on 'ModelContext': An opaque origin's tools cannot be executed.", 'NotSupportedError'));
    var input = inputObject === undefined || inputObject === null ? {} : inputObject;
    var plan = [];
    try {
        Object.keys(input).forEach(function (k) {
            var cs = controlsOf(f).filter(function (c) { return c.getAttribute('name') === k && kindOf(c); });
            if (!cs.length) throw DX("Failed to execute 'executeTool' on 'ModelContext': The form has no control named '" + k + "'.", 'DataError');
            var v = input[k], kind = kindOf(cs[0]);
            if (kind === 'radio' && !cs.some(function (c) { return String(c.value) === String(v); })) throw DX("Failed to execute 'executeTool': '" + v + "' is no choice of '" + k + "'.", 'DataError');
            if (kind === 'select' || kind === 'multi') {
                var vals = kind === 'multi' ? (Array.isArray(v) ? v : [v]) : [v], opts = Array.prototype.map.call(cs[0].options, function (o) { return String(o.value); });
                vals.forEach(function (x) { if (opts.indexOf(String(x)) < 0) throw DX("Failed to execute 'executeTool': '" + x + "' is no option of '" + k + "'.", 'DataError'); });
            }
            plan.push({ cs: cs, v: v, kind: kind });
        });
    } catch (e) { return P.reject(e); }
    wrapSubmit();
    var es = global.__cyberElState, sbtn = submitButtonOf(f);
    var pc = function (on) { if (typeof es !== 'function') return; try { es(f, 8192, on); if (sbtn) es(sbtn, 2048, on); } catch (e) { } };
    var out = new P(function (res, rej) {
        var ex = { done: false, paused: false, inDispatch: false, ev: null, respP: null, formSubmitted: false };
        var poll = null, capture = null, onReset = null;
        var cleanup = function () {
            ex.done = true;
            pc(false);
            if (poll) global.clearInterval(poll);
            if (capture) { try { ow.removeEventListener('submit', capture, true); } catch (e) { } }
            if (onReset) f.removeEventListener('reset', onReset);
            if (EXEC.get(f) === ex) EXEC.delete(f);
        };
        var ok = function (v) { if (ex.done) return; cleanup(); res(v); };
        var fail = function (e, cancel) {
            if (ex.done) return;
            cleanup();
            rej(e);
            if (cancel) { try { dispatchTrusted(t.ctx, new ow.ToolCancelEvent('toolcancel', { toolName: t.name })); } catch (x) { } }
        };
        ex.abort = function () { fail(DX('The tool execution was aborted.', 'AbortError'), true); };
        /* (the controls filled, input and change at each that changed) */
        var fire = function (c) { c.dispatchEvent(new ow.Event('input', { bubbles: true })); c.dispatchEvent(new ow.Event('change', { bubbles: true })); };
        plan.forEach(function (p) {
            var c0 = p.cs[0];
            if (p.kind === 'bool') { var b = boolOf(p.v); if (c0.checked !== b) { c0.checked = b; fire(c0); } }
            else if (p.kind === 'radio') { p.cs.forEach(function (c) { if (String(c.value) === String(p.v) && !c.checked) { c.checked = true; fire(c); } }); }
            else if (p.kind === 'multi') {
                var want = (Array.isArray(p.v) ? p.v : [p.v]).map(String), diff = false;
                Array.prototype.forEach.call(c0.options, function (o) { var sel = want.indexOf(String(o.value)) >= 0; if (o.selected !== sel) { o.selected = sel; diff = true; } });
                if (diff) fire(c0);
            } else { var sv = String(p.v); if (c0.value !== sv) { c0.value = sv; fire(c0); } }
        });
        if (!activeDoc(doc)) { fail(DX("The tool's document is no longer active.", 'AbortError')); return; }
        if (!f.checkValidity()) { fail(DX('The form does not satisfy its constraints.', 'OperationError')); return; }
        if (signal) signal.addEventListener('abort', function () { fail(signal.reason instanceof global.DOMException ? signal.reason : DX('The tool execution was aborted.', 'AbortError'), true); });
        pc(true);
        try { dispatchTrusted(t.ctx, new ow.ToolActivatedEvent('toolactivated', { toolName: t.name })); } catch (e) { }
        if (ex.done) return;
        EXEC.set(f, ex);
        poll = global.setInterval(function () { if (!activeDoc(doc)) fail(DX("The tool's document is no longer active.", 'AbortError'), true); }, 50);
        var finalize = function (direct) {
            if (ex.done || !ex.ev) return;
            ex.inDispatch = false;
            if (!direct && !f.isConnected && !ex.respP) { fail(DX('The form went away.', 'AbortError'), true); return; }
            var e = ex.ev;
            if (!e.defaultPrevented || ex.formSubmitted) { ok(null); return; }
            if (!ex.respP) { fail(DX('The submit was cancelled without respondWith().', 'OperationError')); return; }
            ex.respP.then(function (v) {
                if (typeof v === 'string') { ok(v); return; }
                var j;
                try { j = JSON.stringify(v); } catch (x) { fail(DX('The tool result could not be serialized.', 'OperationError')); return; }
                ok(j === undefined ? null : j);
            }, function () { fail(DX('The tool failed.', 'OperationError')); });
        };
        capture = function (e) {
            if (e.target !== f || ex.done || ex.ev) return;
            ex.ev = e; ex.inDispatch = true; ex.paused = false;
            EVX.set(e, ex);
            P.resolve().then(function () { finalize(false); });
        };
        ow.addEventListener('submit', capture, true);
        if (t.auto) {
            var btn = submitButtonOf(f);
            try { if (btn) f.requestSubmit(btn); else f.requestSubmit(); } catch (e) { fail(DX('The form could not be submitted.', 'OperationError')); return; }
            if (!ex.ev) { if (!ex.done) fail(DX('The form was not submitted.', 'OperationError')); return; }
            finalize(true);
            return;
        }
        var sb = submitButtonOf(f);
        if (!sb) { fail(DX('The form has no submit button and does not submit itself.', 'OperationError')); return; }
        ex.paused = true;
        onReset = function () { ex.abort(); };
        f.addEventListener('reset', onReset);
        try { sb.focus(); } catch (e) { }
    });
    /* (an abort that comes before the caller looks at it is no unhandled rejection) */
    out.catch(function () { });
    return out;
};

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
    /* (its forms from now on: a declarative tool registers when it is inserted, with nothing asking first) */
    var d0 = this;
    try { var ch0 = []; syncDoc(d0, ch0); } catch (e) { }
    return c;
};
Object.defineProperty(gmc, 'name', { value: 'get modelContext' });
Object.defineProperty(global.Document.prototype, 'modelContext', { get: gmc, enumerable: true, configurable: true });
if (global.__cyberSecureOnly) global.__cyberSecureOnly.push([global.Document.prototype, 'modelContext']);
})(typeof globalThis !== 'undefined' ? globalThis : this, typeof window !== 'undefined' ? window : undefined);
