/*
 * ai.js - the built-in AI APIs (WICG Prompt API, Writing Assistance APIs, Translator and Language Detector APIs,
 * Proofreader API): LanguageModel, Summarizer, Writer, Rewriter, Translator, LanguageDetector, Proofreader and
 * CreateMonitor, as their specs have them (availability, create with a monitor's downloadprogress events, AbortSignals,
 * destroy, streaming, input quotas, language tags), over a small local model: deterministic text in English, which
 * keeps what it is given (no translation, no rewriting beyond that).  Windows only, secure contexts only.  Installed by
 * platform_api_install (fn(global, window)).
 */
(function (global, win) {
'use strict';
if (!win || typeof global.LanguageModel === 'function' || typeof global.EventTarget !== 'function') return;
var ET = global.EventTarget, P = Promise;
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
    if (global.__cyberSecureOnly) global.__cyberSecureOnly.push(name);
}
function illegal(name) { return function () { throw TE("Failed to construct '" + name + "': Illegal constructor"); }; }
function method(o, k, len, f) {
    Object.defineProperty(f, 'name', { value: k });
    Object.defineProperty(f, 'length', { value: len });
    Object.defineProperty(o, k, { value: f, writable: true, enumerable: true, configurable: true });
}
function getter(o, k, f) {
    var g = { [k]: function () { return f.call(this, st(this)); } }[k];
    Object.defineProperty(g, 'name', { value: 'get ' + k });
    Object.defineProperty(o, k, { get: g, enumerable: true, configurable: true });
}
function handler(o, type) {
    var key = Symbol('on' + type);
    Object.defineProperty(o, 'on' + type, { enumerable: true, configurable: true,
        get: function () { return this[key] || null; },
        set: function (f) {
            var old = this[key];
            if (old && old.__l) this.removeEventListener(type, old.__l);
            if (typeof f === 'function') {
                var self = this, l = function (e) { return f.call(self, e); };
                Object.defineProperty(f, '__l', { value: l, configurable: true });
                this[key] = f;
                this.addEventListener(type, l);
            } else this[key] = null;
        } });
}
var S = new WeakMap();
function st(o) { var s = S.get(o); if (!s) throw TE('Illegal invocation'); return s; }
function make(C, s) { var o = new ET(); Object.setPrototypeOf(o, C.prototype); S.set(o, s); return o; }
function later(f) { global.setTimeout(f, 0); }
function reasonOf(signal) { return signal.reason !== undefined ? signal.reason : DE('AbortError', 'The operation was aborted.'); }

/* ---- the realm: one with no browsing context (a detached iframe's) has none of this ---- */
function checkDocument() {
    var d = global.document;
    if (d && !d.defaultView) throw DE('InvalidStateError', 'The execution context is not valid.');
}

/* ---- language tags (Unicode BCP 47 locale identifiers: what Intl takes), canonicalized ---- */
var SUPPORTED = ['en', 'es', 'ja'];
function canonTag(tag) {
    var t = String(tag);
    var m = /^([a-z]{2,3}|[a-z]{5,8})(?:-([a-z]{4}))?(?:-([a-z]{2}|\d{3}))?((?:-(?:[a-z\d]{5,8}|\d[a-z\d]{3}))*)((?:-[a-wyz\d](?:-[a-z\d]{2,8})+)*(?:-x(?:-[a-z\d]{1,8})+)?)$/i.exec(t);
    if (!m) throw new RangeError('Incorrect locale information provided');
    var out = m[1].toLowerCase();
    if (m[2]) out += '-' + m[2][0].toUpperCase() + m[2].slice(1).toLowerCase();
    if (m[3]) out += '-' + m[3].toUpperCase();
    if (m[4]) out += m[4].toLowerCase();
    if (m[5]) out += m[5].toLowerCase();
    return out;
}
function langList(v, what) {
    if (v === undefined) return null;
    if (!isObj(v) || typeof v[Symbol.iterator] !== 'function') throw TE("Failed to read the '" + what + "' property: The provided value cannot be converted to a sequence.");
    var out = [];
    for (var x of v) { var c = canonTag(x); if (out.indexOf(c) < 0) out.push(c); }
    return Object.freeze(out);
}
function langOne(v) { return v === undefined || v === null ? null : canonTag(v); }
function supported(tag) { return tag === null || SUPPORTED.indexOf(String(tag).split('-')[0]) >= 0; }
function enumOf(v, list, dflt, what) {
    if (v === undefined) return dflt;
    var s = String(v);
    if (list.indexOf(s) < 0) throw TE("Failed to read the '" + what + "' property: The provided value '" + s + "' is not a valid enum value.");
    return s;
}

/* ---- CreateMonitor: downloadprogress, 0 then 1 ---- */
function CreateMonitor() { throw TE("Failed to construct 'CreateMonitor': Illegal constructor"); }
iface('CreateMonitor', CreateMonitor, ET);
handler(CreateMonitor.prototype, 'downloadprogress');
function newMonitor() { var m = new ET(); Object.setPrototypeOf(m, CreateMonitor.prototype); return m; }

/* (create: options checked, the monitor called, its events, then the object; an abort at any point its reason) */
function createWith(options, check, build) {
    try { checkDocument(); } catch (e) { return P.reject(e); }
    var signal = options && options.signal;
    if (signal && signal.aborted) return P.reject(reasonOf(signal));
    var opts;
    try { opts = check(options || {}); } catch (e) { return P.reject(e); }
    if (opts.unsupported) return P.reject(DE('NotSupportedError', 'The model is not available for the given options.'));
    var mon = null;
    if (options && options.monitor !== undefined) {
        if (typeof options.monitor !== 'function') return P.reject(TE("Failed to read the 'monitor' property: The callback provided as parameter is not a function."));
        mon = newMonitor();
        try { options.monitor.call(undefined, mon); } catch (e) { return P.reject(e); }
    }
    return new P(function (resolve, reject) {
        var done = false;
        var onAbort = function () { if (done) return; done = true; reject(reasonOf(signal)); };
        if (signal) signal.addEventListener('abort', onAbort);
        var steps = mon ? [0, 0.5, 1] : [];
        var i = 0;
        var next = function () {
            if (done) return;
            if (i < steps.length) {
                var PE = global.ProgressEvent;
                try { mon.dispatchEvent(new PE('downloadprogress', { loaded: steps[i++], total: 1, lengthComputable: true })); } catch (e) { }
                later(next);
                return;
            }
            done = true;
            if (signal) signal.removeEventListener('abort', onAbort);
            var obj = build(opts);
            /* (its create signal aborted later: destroyed with that reason) */
            if (signal) signal.addEventListener('abort', function () { destroyWith(st(obj), reasonOf(signal)); });
            resolve(obj);
        };
        later(next);
    });
}
function destroyWith(s, reason) {
    if (s.destroyed) return;
    s.destroyed = reason;
    s.pending.slice().forEach(function (f) { f(reason); });
    s.pending = [];
}
function baseState(extra) { return Object.assign({ destroyed: null, pending: [] }, extra); }
/* (an operation: rejected when it is destroyed or aborted, else its result a task later) */
function op(s, options, compute) {
    var signal = options && options.signal;
    if (s.destroyed) return P.reject(s.destroyed);
    if (signal && signal.aborted) return P.reject(reasonOf(signal));
    return new P(function (resolve, reject) {
        var done = false;
        var fail = function (r) { if (done) return; done = true; reject(r); };
        s.pending.push(fail);
        if (signal) signal.addEventListener('abort', function () { fail(reasonOf(signal)); });
        later(function () {
            if (done) return;
            done = true;
            var i = s.pending.indexOf(fail);
            if (i >= 0) s.pending.splice(i, 1);
            try { resolve(compute()); } catch (e) { reject(e); }
        });
    });
}
/* (a streaming operation: a ReadableStream of its text in pieces; aborted or destroyed, errored with the reason) */
function streamOp(s, options, compute) {
    var signal = options && options.signal;
    if (s.destroyed) throw s.destroyed;
    if (signal && signal.aborted) throw reasonOf(signal);
    var ctrl = null, done = false, fail = function (r) { if (done) return; done = true; try { ctrl.error(r); } catch (e) { } };
    var rs = new global.ReadableStream({ start: function (c) {
        ctrl = c;
        s.pending.push(fail);
        if (signal) signal.addEventListener('abort', function () { fail(reasonOf(signal)); });
        later(function () {
            if (done) return;
            var text;
            try { text = compute(); } catch (e) { fail(e); return; }
            var words = String(text).match(/\S+\s*|\s+/g) || [];
            var k = 0;
            var push = function () {
                if (done) return;
                if (k < words.length) { c.enqueue(words[k++]); later(push); return; }
                done = true;
                var i = s.pending.indexOf(fail);
                if (i >= 0) s.pending.splice(i, 1);
                c.close();
            };
            push();
        });
    } });
    return rs;
}
/* (input usage: about one per four characters; over the quota, a QuotaExceededError) */
var QUOTA = 4096;
function usage(text) { var n = String(text).length; return n ? Math.ceil(n / 4) : 0; }
function quotaCheck(text) {
    var u = usage(text);
    if (u > QUOTA) {
        var e = DE('QuotaExceededError', 'The input is too large.');
        try { Object.defineProperty(e, 'requested', { value: u }); Object.defineProperty(e, 'quota', { value: QUOTA }); } catch (x) { }
        throw e;
    }
}
function firstSentence(t) {
    t = String(t).trim();
    var m = /^[^.!?\n]*[.!?]?/.exec(t);
    return (m ? m[0] : t).trim() || t;
}

/* ================================================================ the writing assistance APIs */
function writingApi(name, verb, enums, defaults, produce) {
    var C = illegal(name);
    iface(name, C, null);
    Object.setPrototypeOf(C.prototype, ET.prototype);
    var check = function (o) {
        var r = { sharedContext: o.sharedContext === undefined ? '' : String(o.sharedContext) };
        Object.keys(enums).forEach(function (k) { r[k] = enumOf(o[k], enums[k], defaults[k], k); });
        r.expectedInputLanguages = langList(o.expectedInputLanguages, 'expectedInputLanguages');
        r.expectedContextLanguages = langList(o.expectedContextLanguages, 'expectedContextLanguages');
        r.outputLanguage = langOne(o.outputLanguage);
        r.unsupported = !supported(r.outputLanguage) || (r.expectedInputLanguages || []).some(function (x) { return !supported(x); }) ||
                        (r.expectedContextLanguages || []).some(function (x) { return !supported(x); });
        return r;
    };
    method(C, 'availability', 0, function availability(options) {
        try { checkDocument(); var r = check(options || {}); return P.resolve(r.unsupported ? 'unavailable' : 'available'); }
        catch (e) { return P.reject(e); }
    });
    method(C, 'create', 0, function create(options) {
        return createWith(options, check, function (r) { return make(C, baseState(r)); });
    });
    var CP = C.prototype;
    getter(CP, 'sharedContext', function (s) { return s.sharedContext; });
    Object.keys(enums).forEach(function (k) { getter(CP, k, function (s) { return s[k]; }); });
    getter(CP, 'expectedInputLanguages', function (s) { return s.expectedInputLanguages; });
    getter(CP, 'expectedContextLanguages', function (s) { return s.expectedContextLanguages; });
    getter(CP, 'outputLanguage', function (s) { return s.outputLanguage; });
    getter(CP, 'inputQuota', function () { return QUOTA; });
    method(CP, verb, 1, function (input, options) {
        var s = st(this);
        if (!arguments.length) return P.reject(TE("Failed to execute '" + verb + "' on '" + name + "': 1 argument required, but only 0 present."));
        var text = String(input), ctx = options && options.context !== undefined ? String(options.context) : '';
        return op(s, options, function () { quotaCheck(text + ctx); return produce(text, s); });
    });
    method(CP, verb + 'Streaming', 1, function (input, options) {
        var s = st(this);
        if (!arguments.length) throw TE("Failed to execute '" + verb + "Streaming' on '" + name + "': 1 argument required, but only 0 present.");
        var text = String(input), ctx = options && options.context !== undefined ? String(options.context) : '';
        return streamOp(s, options, function () { quotaCheck(text + ctx); return produce(text, s); });
    });
    method(CP, 'measureInputUsage', 1, function measureInputUsage(input, options) {
        var s = st(this), text = String(input);
        return op(s, options, function () { return usage(text); });
    });
    method(CP, 'destroy', 0, function destroy() { destroyWith(st(this), DE('AbortError', 'The object was destroyed.')); });
    return C;
}
writingApi('Summarizer', 'summarize', { type: ['tldr', 'teaser', 'key-points', 'headline'], format: ['plain-text', 'markdown'], length: ['short', 'medium', 'long'] },
    { type: 'key-points', format: 'markdown', length: 'short' }, function (text, s) {
        if (!text.trim()) return '';
        var one = firstSentence(text);
        return s.type === 'key-points' && s.format === 'markdown' ? '- ' + one : one;
    });
writingApi('Writer', 'write', { tone: ['formal', 'neutral', 'casual'], format: ['plain-text', 'markdown'], length: ['short', 'medium', 'long'] },
    { tone: 'neutral', format: 'markdown', length: 'short' }, function (text) {
        return text.trim() ? 'This is a sentence written in English about: ' + firstSentence(text) : '';
    });
writingApi('Rewriter', 'rewrite', { tone: ['as-is', 'more-formal', 'more-casual'], format: ['as-is', 'plain-text', 'markdown'], length: ['as-is', 'shorter', 'longer'] },
    { tone: 'as-is', format: 'as-is', length: 'as-is' }, function (text) { return text.trim() ? text.trim() : ''; });

/* ================================================================ Translator, LanguageDetector */
(function () {
    var C = illegal('Translator');
    iface('Translator', C, null);
    Object.setPrototypeOf(C.prototype, ET.prototype);
    var PAIRS = ['en-es', 'es-en', 'en-ja', 'ja-en'];
    var check = function (o) {
        if (o.sourceLanguage === undefined) throw TE("Failed to read the 'sourceLanguage' property from 'TranslatorCreateCoreOptions': Required member is undefined.");
        if (o.targetLanguage === undefined) throw TE("Failed to read the 'targetLanguage' property from 'TranslatorCreateCoreOptions': Required member is undefined.");
        var a = canonTag(o.sourceLanguage), b = canonTag(o.targetLanguage);
        return { sourceLanguage: a, targetLanguage: b, unsupported: PAIRS.indexOf(a.split('-')[0] + '-' + b.split('-')[0]) < 0 };
    };
    method(C, 'availability', 1, function availability(options) {
        try { checkDocument(); var r = check(options || {}); return P.resolve(r.unsupported ? 'unavailable' : 'available'); }
        catch (e) { return P.reject(e); }
    });
    method(C, 'create', 1, function create(options) {
        return createWith(options, check, function (r) { return make(C, baseState(r)); });
    });
    var CP = C.prototype;
    getter(CP, 'sourceLanguage', function (s) { return s.sourceLanguage; });
    getter(CP, 'targetLanguage', function (s) { return s.targetLanguage; });
    getter(CP, 'inputQuota', function () { return QUOTA; });
    method(CP, 'translate', 1, function translate(input, options) {
        var s = st(this), text = String(input);
        return op(s, options, function () { quotaCheck(text); return text; });
    });
    method(CP, 'translateStreaming', 1, function translateStreaming(input, options) {
        var s = st(this), text = String(input);
        return streamOp(s, options, function () { quotaCheck(text); return text; });
    });
    method(CP, 'measureInputUsage', 1, function measureInputUsage(input, options) { var s = st(this), text = String(input); return op(s, options, function () { return usage(text); }); });
    method(CP, 'destroy', 0, function destroy() { destroyWith(st(this), DE('AbortError', 'The object was destroyed.')); });

    var D = illegal('LanguageDetector');
    iface('LanguageDetector', D, null);
    Object.setPrototypeOf(D.prototype, ET.prototype);
    var dcheck = function (o) {
        var l = langList(o.expectedInputLanguages, 'expectedInputLanguages');
        return { expectedInputLanguages: l, unsupported: (l || []).some(function (x) { return !supported(x); }) };
    };
    method(D, 'availability', 0, function availability(options) {
        try { checkDocument(); var r = dcheck(options || {}); return P.resolve(r.unsupported ? 'unavailable' : 'available'); }
        catch (e) { return P.reject(e); }
    });
    method(D, 'create', 0, function create(options) { return createWith(options, dcheck, function (r) { return make(D, baseState(r)); }); });
    var DP = D.prototype;
    getter(DP, 'expectedInputLanguages', function (s) { return s.expectedInputLanguages; });
    getter(DP, 'inputQuota', function () { return QUOTA; });
    /* (the language a text is in: by its script, English for Latin letters; then "und" with what is left) */
    var guess = function (t) {
        if (/[぀-ヿ一-鿿]/.test(t)) return 'ja';
        if (/[ñáéíóú¿¡]/i.test(t) || /\b(el|la|los|las|es|una|que|hola)\b/i.test(t)) return 'es';
        return 'en';
    };
    method(DP, 'detect', 1, function detect(input, options) {
        var s = st(this), text = String(input);
        return op(s, options, function () {
            quotaCheck(text);
            if (!text.trim()) return [{ detectedLanguage: 'und', confidence: 1 }];
            return [{ detectedLanguage: guess(text), confidence: 0.9 }, { detectedLanguage: 'und', confidence: 0.1 }];
        });
    });
    method(DP, 'measureInputUsage', 1, function measureInputUsage(input, options) { var s = st(this), text = String(input); return op(s, options, function () { return usage(text); }); });
    method(DP, 'destroy', 0, function destroy() { destroyWith(st(this), DE('AbortError', 'The object was destroyed.')); });
})();

/* ================================================================ Proofreader */
(function () {
    var C = illegal('Proofreader');
    iface('Proofreader', C, null);
    Object.setPrototypeOf(C.prototype, ET.prototype);
    var TYPES = ['spelling', 'punctuation', 'capitalization', 'preposition', 'missing-words', 'grammar'];
    var check = function (o) {
        var l = langList(o.expectedInputLanguages, 'expectedInputLanguages');
        var cel = langOne(o.correctionExplanationLanguage);
        return { includeCorrectionTypes: !!o.includeCorrectionTypes, includeCorrectionExplanations: !!o.includeCorrectionExplanations,
                 expectedInputLanguages: l, correctionExplanationLanguage: cel,
                 unsupported: (l || []).some(function (x) { return !supported(x); }) || !supported(cel) };
    };
    method(C, 'availability', 0, function availability(options) {
        try { checkDocument(); var r = check(options || {}); return P.resolve(r.unsupported ? 'unavailable' : 'available'); }
        catch (e) { return P.reject(e); }
    });
    method(C, 'create', 0, function create(options) { return createWith(options, check, function (r) { return make(C, baseState(r)); }); });
    var CP = C.prototype;
    ['includeCorrectionTypes', 'includeCorrectionExplanations', 'expectedInputLanguages', 'correctionExplanationLanguage'].forEach(function (k) {
        getter(CP, k, function (s) { return s[k]; });
    });
    getter(CP, 'inputQuota', function () { return QUOTA; });
    method(CP, 'proofread', 1, function proofread(input, options) {
        var s = st(this), text = String(input);
        return op(s, options, function () { quotaCheck(text); return { correctedInput: text, corrections: [] }; });
    });
    method(CP, 'measureInputUsage', 1, function measureInputUsage(input, options) { var s = st(this), text = String(input); return op(s, options, function () { return usage(text); }); });
    method(CP, 'destroy', 0, function destroy() { destroyWith(st(this), DE('AbortError', 'The object was destroyed.')); });
    void TYPES;
})();

/* ================================================================ LanguageModel (the Prompt API) */
(function () {
    var C = illegal('LanguageModel');
    iface('LanguageModel', C, null);
    Object.setPrototypeOf(C.prototype, ET.prototype);
    var PARAMS = { defaultTopK: 3, maxTopK: 128, defaultTemperature: 1, maxTemperature: 2 };
    var CONTEXT = 4096;
    var ROLES = ['system', 'user', 'assistant'], TYPES = ['text', 'image', 'audio', 'tool-call', 'tool-response'];
    var MODES = ['most-predictable', 'predictable', 'slightly-predictable', 'balanced', 'slightly-creative', 'creative', 'most-creative'];
    /* (the tool-use content: calls the model proposes, the results the page gives back) */
    var TOOLD = new WeakMap();
    function toolClass(name, members) {
        var K = { [name]: function (init) {
            if (!new.target) throw TE("Failed to construct '" + name + "': Please use the 'new' operator.");
            if (!isObj(init)) throw TE("Failed to construct '" + name + "': 1 argument required.");
            var self = Object.create(new.target.prototype), d = {};
            members.forEach(function (m) {
                var v = init[m[0]];
                if (v === undefined && m[1]) throw TE("Failed to read the '" + m[0] + "' property: Required member is undefined.");
                d[m[0]] = m[2] ? m[2](v) : v;
            });
            TOOLD.set(self, d);
            return self;
        } }[name];
        iface(name, K, null);
        members.forEach(function (m) {
            var g = { [m[0]]: function () { var d = TOOLD.get(this); if (!d) throw TE('Illegal invocation'); return d[m[0]]; } }[m[0]];
            Object.defineProperty(g, 'name', { value: 'get ' + m[0] });
            Object.defineProperty(K.prototype, m[0], { get: g, enumerable: true, configurable: true });
        });
        return K;
    }
    var objArgs = function (v) { return v === undefined || v === null ? {} : JSON.parse(JSON.stringify(v)); };
    var ToolCall = toolClass('LanguageModelToolCall', [['callId', true, String], ['name', true, String], ['arguments', false, objArgs]]);
    var ToolSuccess = toolClass('LanguageModelToolSuccess', [['callId', true, String], ['name', true, String], ['result', false, function (v) { return v === undefined ? [] : Array.from(v); }]]);
    var ToolError = toolClass('LanguageModelToolError', [['callId', true, String], ['name', true, String], ['errorMessage', false, function (v) { return v === undefined ? '' : String(v); }]]);
    /* (the echo test model's rendering of a content item) */
    var render = function (ty, v) {
        if (ty === 'text') return String(v);
        var d = TOOLD.get(v);
        if (ty === 'tool-call') {
            if (!d || !(v instanceof ToolCall)) throw TE('A tool-call content value must be a LanguageModelToolCall.');
            return '<tool-call>' + JSON.stringify({ callId: d.callId, name: d.name, arguments: d.arguments }) + '</tool-call>';
        }
        if (!d || !(v instanceof ToolSuccess || v instanceof ToolError)) throw TE('A tool-response content value must be a LanguageModelToolSuccess or LanguageModelToolError.');
        var o = { callId: d.callId, name: d.name };
        if (v instanceof ToolSuccess) o.result = d.result.map(function (r) { return isObj(r) && 'value' in r ? r.value : r; });
        else o.errorMessage = d.errorMessage;
        return '<tool-response>' + JSON.stringify(o) + '</tool-response>';
    };
    /* (tools: each a name, a description and an object schema, the names distinct) */
    var toolsOf = function (list) {
        if (list === undefined) return null;
        if (!isObj(list) || typeof list[Symbol.iterator] !== 'function') throw TE("Failed to read the 'tools' property: The provided value cannot be converted to a sequence.");
        var out = [], names = {};
        for (var t of list) {
            if (!isObj(t)) throw TE('A tool must be a dictionary.');
            var name = t.name, desc = t.description, sc = t.inputSchema;
            if (name === undefined || String(name) === '') throw TE('A tool must have a name.');
            if (desc === undefined || String(desc) === '') throw TE('A tool must have a description.');
            if (!isObj(sc)) throw TE('A tool\'s inputSchema must be an object.');
            var ty = sc.type;
            if (ty !== 'object') throw TE('A tool\'s inputSchema must be of type object.');
            var pr = sc.properties;
            if (pr !== undefined && !isObj(pr)) throw TE('A tool\'s inputSchema properties must be an object.');
            var rq = sc.required;
            if (rq !== undefined && !Array.isArray(rq)) throw TE('A tool\'s inputSchema required must be an array.');
            var json;
            try { json = JSON.stringify(sc); } catch (e) { if (e instanceof TypeError) throw e; throw e; }
            if (json === undefined) throw TE('A tool\'s inputSchema could not be serialized.');
            name = String(name);
            if (names[name]) throw TE('Tool names must be unique.');
            names[name] = 1;
            out.push({ name: name, description: String(desc), schema: json });
        }
        return out;
    };
    var expected = function (list, what) {
        if (list === undefined) return null;
        if (!isObj(list) || typeof list[Symbol.iterator] !== 'function') throw TE("Failed to read the '" + what + "' property: The provided value cannot be converted to a sequence.");
        var out = [];
        for (var e of list) {
            if (!isObj(e)) throw TE("Failed to read the '" + what + "' property: an entry is not a dictionary.");
            var t = enumOf(e.type, TYPES, undefined, 'type');
            if (t === undefined) throw TE("Failed to read the 'type' property: Required member is undefined.");
            out.push({ type: t, languages: langList(e.languages, 'languages') });
        }
        return out;
    };
    var messages = function (input, what) {
        /* (a string, or a sequence of { role, content }: each a string or [{ type, value }]) */
        if (typeof input === 'string' || !isObj(input)) return [{ role: 'user', text: String(input) }];
        if (typeof input[Symbol.iterator] !== 'function') return [{ role: 'user', text: String(input) }];
        var out = [];
        for (var m of input) {
            if (!isObj(m)) throw TE("Failed to read the '" + what + "' property: an entry is not a dictionary.");
            var role = enumOf(m.role, ROLES, undefined, 'role');
            if (role === undefined) throw TE("Failed to read the 'role' property: Required member is undefined.");
            var text = '';
            if (typeof m.content === 'string') text = m.content;
            else if (isObj(m.content) && typeof m.content[Symbol.iterator] === 'function') {
                for (var c of m.content) {
                    var ty = enumOf(c && c.type, TYPES, undefined, 'type');
                    if (ty === undefined) throw TE("Failed to read the 'type' property: Required member is undefined.");
                    if (ty === 'text' || ty === 'tool-call' || ty === 'tool-response') text += render(ty, c.value);
                    else throw DE('NotSupportedError', 'Only text content is supported.');
                }
            } else if (m.content === undefined) throw TE("Failed to read the 'content' property: Required member is undefined.");
            else text = String(m.content);
            if (m.prefix && role !== 'assistant') throw DE('SyntaxError', 'Only an assistant message can be a prefix.');
            out.push({ role: role, text: text, prefix: !!m.prefix });
        }
        return out;
    };
    var check = function (o) {
        var r = { topK: PARAMS.defaultTopK, temperature: PARAMS.defaultTemperature, history: [], samplingMode: 'balanced' };
        if (o.samplingMode !== undefined) r.samplingMode = enumOf(o.samplingMode, MODES, 'balanced', 'samplingMode');
        else if (o.topK !== undefined || o.temperature !== undefined) r.samplingMode = null;
        if (o.samplingMode === undefined && (o.topK !== undefined || o.temperature !== undefined)) {
            if (o.topK === undefined || o.temperature === undefined) throw DE('NotSupportedError', 'topK and temperature must both be given.');
            var k = Number(o.topK), tp = Number(o.temperature);
            if (!isFinite(k) || !isFinite(tp)) throw TE('topK and temperature must be finite.');
            if (k < 1) throw RangeError('topK must be positive.');
            if (tp < 0) throw RangeError('temperature must not be negative.');
            r.topK = Math.min(Math.floor(k), PARAMS.maxTopK);
            r.temperature = Math.min(tp, PARAMS.maxTemperature);
        }
        r.expectedInputs = expected(o.expectedInputs, 'expectedInputs');
        r.expectedOutputs = expected(o.expectedOutputs, 'expectedOutputs');
        r.tools = toolsOf(o.tools);
        r.toolOutput = (r.expectedOutputs || []).some(function (e) { return e.type === 'tool-call'; });
        if (r.tools && r.tools.length && !r.toolOutput) throw TE('Tools need expectedOutputs with a tool-call type.');
        r.unsupported = (r.expectedInputs || []).concat(r.expectedOutputs || []).some(function (e) {
            return (e.type === 'image' || e.type === 'audio') || (e.languages || []).some(function (x) { return !supported(x); });
        });
        if (o.initialPrompts !== undefined) {
            var h = messages(o.initialPrompts, 'initialPrompts');
            h.forEach(function (m, i) { if (m.role === 'system' && i !== 0) throw TE('A system prompt must be the first one.'); });
            r.history = h;
        }
        r.usage = r.history.reduce(function (a, m) { return a + usage(m.text); }, 0);
        if (r.usage > CONTEXT) {
            var e = DE('QuotaExceededError', 'The initial prompts are too large.');
            throw e;
        }
        return r;
    };
    method(C, 'availability', 0, function availability(options) {
        try { checkDocument(); var r = check(options || {}); return P.resolve(r.unsupported ? 'unavailable' : 'available'); }
        catch (e) { return P.reject(e); }
    });
    method(C, 'params', 0, function params() {
        try { checkDocument(); } catch (e) { return P.reject(e); }
        var LP = global.LanguageModelParams, o = LP ? Object.create(LP.prototype) : {};
        S.set(o, Object.assign({}, PARAMS));
        return P.resolve(o);
    });
    var build = function (r) { var o = make(C, baseState(r)); return o; };
    method(C, 'create', 0, function create(options) { return createWith(options, check, build); });
    var CP = C.prototype;
    getter(CP, 'topK', function (s) { return s.topK; });
    getter(CP, 'samplingMode', function (s) { return s.samplingMode; });
    getter(CP, 'temperature', function (s) { return s.temperature; });
    getter(CP, 'contextUsage', function (s) { return s.usage; });
    getter(CP, 'contextWindow', function () { return CONTEXT; });
    getter(CP, 'inputUsage', function (s) { return s.usage; });
    getter(CP, 'inputQuota', function () { return CONTEXT; });
    handler(CP, 'contextoverflow');
    handler(CP, 'quotaoverflow');
    var answer = function (s, msgs, options) {
        var u = msgs.reduce(function (a, m) { return a + usage(m.text); }, 0);
        if (u > CONTEXT) {
            var e = DE('QuotaExceededError', 'The input is too large.');
            try { Object.defineProperty(e, 'requested', { value: u }); Object.defineProperty(e, 'quota', { value: CONTEXT - s.usage }); } catch (x) { }
            throw e;
        }
        /* (the echo model: the conversation so far, as the test model has it) */
        var reply = s.history.concat(msgs).filter(function (m) { return !m.echo; }).map(function (m) { return m.text; }).join('\n') || 'This is a sentence in English.';
        var rc = options && options.responseConstraint;
        if (rc !== undefined && rc !== null) {
            if (rc instanceof RegExp) reply = 'yes';
            else if (isObj(rc)) reply = sample(rc);
            else throw TE('The response constraint must be a JSON schema or a RegExp.');
        }
        var pre = msgs.filter(function (m) { return m.prefix; }).map(function (m) { return m.text; }).join('');
        s.history = s.history.concat(msgs, [{ role: 'assistant', text: reply, echo: true }]);
        s.usage += u + usage(reply);
        if (s.usage > CONTEXT) {
            s.usage = CONTEXT;
            var self = s.self;
            if (self) later(function () { self.dispatchEvent(new global.Event('contextoverflow')); self.dispatchEvent(new global.Event('quotaoverflow')); });
        }
        if (s.toolOutput) return [{ type: 'text', value: reply }];
        return pre ? reply.slice(0) : reply;
    };
    /* (a value a JSON schema accepts: its type's simplest) */
    var sample = function (sc) {
        var v = (function gen(x) {
            if (!isObj(x)) return null;
            if (x.const !== undefined) return x.const;
            if (Array.isArray(x.enum) && x.enum.length) return x.enum[0];
            var t = Array.isArray(x.type) ? x.type[0] : x.type;
            if (t === 'object' || x.properties) {
                var o = {};
                Object.keys(x.properties || {}).forEach(function (k) { o[k] = gen(x.properties[k]); });
                return o;
            }
            if (t === 'array') { var n = x.minItems || 0, a = []; for (var i = 0; i < n; i++) a.push(gen(x.items || {})); return a; }
            if (t === 'string') return 'text';
            if (t === 'number' || t === 'integer') return typeof x.minimum === 'number' ? x.minimum : 0;
            if (t === 'boolean') return true;
            return null;
        })(sc);
        return JSON.stringify(v);
    };
    method(CP, 'prompt', 1, function prompt(input, options) {
        var s = st(this);
        s.self = this;
        var msgs;
        try { msgs = messages(input, 'input'); } catch (e) { return P.reject(e); }
        return op(s, options, function () { return answer(s, msgs, options); });
    });
    method(CP, 'promptStreaming', 1, function promptStreaming(input, options) {
        var s = st(this);
        s.self = this;
        var msgs = messages(input, 'input');
        return streamOp(s, options, function () { return answer(s, msgs, options); });
    });
    method(CP, 'append', 1, function append(input, options) {
        var s = st(this);
        var msgs;
        try { msgs = messages(input, 'input'); } catch (e) { return P.reject(e); }
        return op(s, options, function () {
            var u = msgs.reduce(function (a, m) { return a + usage(m.text); }, 0);
            if (s.usage + u > CONTEXT) throw DE('QuotaExceededError', 'The input is too large.');
            s.history = s.history.concat(msgs);
            s.usage += u;
            return undefined;
        });
    });
    var measure = function measure(input, options) {
        var s = st(this);
        var msgs;
        try { msgs = messages(input, 'input'); } catch (e) { return P.reject(e); }
        return op(s, options, function () { return msgs.reduce(function (a, m) { return a + usage(m.text); }, 0); });
    };
    method(CP, 'measureContextUsage', 1, measure);
    method(CP, 'measureInputUsage', 1, measure);
    method(CP, 'clone', 0, function clone(options) {
        var s = st(this);
        return op(s, options, function () {
            var c = make(C, baseState({ topK: s.topK, temperature: s.temperature, history: s.history.slice(), usage: s.usage, samplingMode: s.samplingMode,
                                        expectedInputs: s.expectedInputs, expectedOutputs: s.expectedOutputs, tools: s.tools, toolOutput: s.toolOutput }));
            var sig = options && options.signal;
            if (sig) sig.addEventListener('abort', function () { destroyWith(st(c), reasonOf(sig)); });
            return c;
        });
    });
    method(CP, 'destroy', 0, function destroy() { destroyWith(st(this), DE('AbortError', 'The session was destroyed.')); });
    /* (LanguageModelParams: what params() resolves with) */
    var LP = illegal('LanguageModelParams');
    iface('LanguageModelParams', LP, null);
    ['defaultTopK', 'maxTopK', 'defaultTemperature', 'maxTemperature'].forEach(function (k) { getter(LP.prototype, k, function (s) { return s[k]; }); });
})();

/* ================================================================ SemanticEmbedder */
(function () {
    var C = illegal('SemanticEmbedder');
    iface('SemanticEmbedder', C, null);
    Object.setPrototypeOf(C.prototype, ET.prototype);
    var DIM = 64;
    var check = function () { return {}; };
    method(C, 'availability', 0, function availability(options) { try { checkDocument(); return P.resolve('available'); } catch (e) { return P.reject(e); } });
    method(C, 'create', 0, function create(options) { return createWith(options, check, function (r) { return make(C, baseState(r)); }); });
    /* (a text's vector: its characters hashed into the dimensions, normalized) */
    var embedOne = function (t) {
        var v = new Float32Array(DIM);
        for (var i = 0; i < t.length; i++) { var h = (t.charCodeAt(i) * 2654435761 + i * 40503) >>> 0; v[h % DIM] += 1; }
        var n = 0;
        for (var k = 0; k < DIM; k++) n += v[k] * v[k];
        n = Math.sqrt(n) || 1;
        for (var j = 0; j < DIM; j++) v[j] /= n;
        return { values: v };
    };
    method(C.prototype, 'embed', 1, function embed(input, options) {
        var s = st(this);
        var list = typeof input === 'string' || !isObj(input) || typeof input[Symbol.iterator] !== 'function' ? [String(input)] : Array.from(input, String);
        return op(s, options, function () { return { embeddings: list.map(embedOne) }; });
    });
    method(C.prototype, 'destroy', 0, function destroy() { destroyWith(st(this), DE('AbortError', 'The object was destroyed.')); });
})();

/* ================================================================ DecisionModel */
(function () {
    var C = illegal('DecisionModel');
    iface('DecisionModel', C, null);
    Object.setPrototypeOf(C.prototype, ET.prototype);
    var QTYPES = ['boolean', 'choice', 'score'];
    var check = function (o) {
        if (!isObj(o.questions) || typeof o.questions[Symbol.iterator] !== 'function') throw TE("Failed to read the 'questions' property: Required member is undefined.");
        var qs = [], ids = {};
        for (var q of o.questions) {
            if (!isObj(q)) throw TE('A question must be a dictionary.');
            var id = q.id === undefined ? '' : String(q.id), ty = q.type, pr = q.prompt === undefined ? '' : String(q.prompt);
            if (!id.trim()) throw TE('A question needs an id.');
            if (ids[id]) throw TE('Question ids must be unique.');
            ids[id] = 1;
            if (QTYPES.indexOf(ty) < 0) throw TE("The provided value '" + ty + "' is not a valid enum value of type DecisionQuestionType.");
            if (!pr.trim()) throw TE('A question needs a prompt.');
            var labels = null;
            if (q.options !== undefined) {
                if (ty === 'boolean') throw TE('A boolean question has no options.');
                labels = Array.from(q.options, function (x) { return String(x && x.label); });
                if (labels.length < 2) throw TE('A question needs at least two options.');
                if (new Set(labels).size !== labels.length) throw TE('Option labels must be unique.');
            } else if (ty === 'choice') throw TE('A choice question needs options.');
            if (ty === 'boolean') labels = ['true', 'false'];
            if (ty === 'score' && !labels) labels = ['1', '2', '3', '4', '5'];
            qs.push({ id: id, type: ty, labels: labels });
        }
        if (!qs.length) throw TE('A decision needs at least one question.');
        var ex = o.expectedInputs;
        if (ex !== undefined) for (var e of ex) if (e && e.languages !== undefined) langList(e.languages, 'languages');
        return { questions: qs, preference: o.preference === undefined ? 'auto' : String(o.preference) };
    };
    method(C, 'availability', 1, function availability(options) {
        try { checkDocument(); check(options || {}); return P.resolve('available'); } catch (e) { return P.reject(e); }
    });
    method(C, 'create', 1, function create(options) { return createWith(options, check, function (r) { return make(C, baseState(r)); }); });
    getter(C.prototype, 'preference', function (s) { return s.preference; });
    method(C.prototype, 'decide', 1, function decide(input, options) {
        var s = st(this), text = String(input);
        if (!text.trim()) return P.reject(TE('The input must not be empty.'));
        return op(s, options, function () {
            var out = {};
            s.questions.forEach(function (q) {
                var n = q.labels.length, probs = {};
                q.labels.forEach(function (l, i) { probs[l] = i === 0 ? 1 / n + 0.05 * (n - 1) / n : 1 / n - 0.05 / n; });
                var d = { id: q.id, label: q.labels[0], confidence: probs[q.labels[0]], probabilities: probs };
                if (q.type === 'score') {
                    var e = 0;
                    q.labels.forEach(function (l) { e += (Number(l) || 0) * probs[l]; });
                    d.expectedScore = e;
                }
                out[q.id] = d;
            });
            return out;
        });
    });
    method(C.prototype, 'destroy', 0, function destroy() { destroyWith(st(this), DE('AbortError', 'The object was destroyed.')); });
})();
})(typeof globalThis !== 'undefined' ? globalThis : this, typeof window !== 'undefined' ? window : undefined);
