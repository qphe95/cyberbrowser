/*
 * scheduler.js - Prioritized Task Scheduling (WICG): scheduler.postTask / scheduler.yield, TaskController, TaskSignal
 * (and TaskSignal.any), TaskPriorityChangeEvent.  Tasks run one per event-loop turn (a timeout of 0), the highest
 * priority first, in posting order within one; a yield continuation goes before tasks of its priority.  Windows and
 * workers.  Installed by platform_api_install (fn(global, window)).
 */
(function (global, win) {
'use strict';
if (typeof global.TaskController === 'function' || typeof global.AbortController !== 'function' || typeof global.AbortSignal !== 'function') return;
var P = Promise;
function TE(m) { return new TypeError(m); }
function DE(name, m) { return new global.DOMException(m, name); }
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
var PRIS = ['user-blocking', 'user-visible', 'background'];
var pri = function (v, what) {
    var s = String(v);
    if (PRIS.indexOf(s) < 0) throw TE("Failed to read the '" + what + "' property: The provided value '" + s + "' is not a valid enum value of type TaskPriority.");
    return s;
};
var dispatchTrusted = function (t, e) { return typeof global.__cyberDispatchTrusted === 'function' ? global.__cyberDispatchTrusted(t, e) : t.dispatchEvent(e); };

/* ================================================================ TaskPriorityChangeEvent */
var EV = new WeakMap();
var TaskPriorityChangeEvent = function (type, init) {
    if (!new.target) throw TE("Failed to construct 'TaskPriorityChangeEvent': Please use the 'new' operator");
    if (arguments.length < 2) throw TE("Failed to construct 'TaskPriorityChangeEvent': 2 arguments required, but only " + arguments.length + ' present.');
    if (!isObj(init) || init.previousPriority === undefined) throw TE("Failed to read the 'previousPriority' property from 'TaskPriorityChangeEventInit': Required member is undefined.");
    var p = pri(init.previousPriority, 'previousPriority');
    var self = Reflect.construct(global.Event, [type, init], new.target);
    EV.set(self, p);
    return self;
};
iface('TaskPriorityChangeEvent', TaskPriorityChangeEvent, global.Event);
Object.defineProperty(TaskPriorityChangeEvent, 'length', { value: 2 });
(function () {
    var g = function () { if (!EV.has(this)) throw TE('Illegal invocation'); return EV.get(this); };
    Object.defineProperty(g, 'name', { value: 'get previousPriority' });
    Object.defineProperty(TaskPriorityChangeEvent.prototype, 'previousPriority', { get: g, enumerable: true, configurable: true });
})();

/* ================================================================ TaskSignal */
var SIG = new WeakMap();      /* (signal -> { priority, source (a TaskSignal it follows) }) */
var TaskSignal = function () { throw TE("Failed to construct 'TaskSignal': Illegal constructor"); };
iface('TaskSignal', TaskSignal, global.AbortSignal);
var priorityOf = function (s) { var d = SIG.get(s); return d ? d.priority : 'user-visible'; };
var setPri = function (sig, p) {
    var d = SIG.get(sig);
    if (!d || d.priority === p) return;
    var prev = d.priority;
    d.priority = p;
    dispatchTrusted(sig, new TaskPriorityChangeEvent('prioritychange', { previousPriority: prev }));
    (d.followers || []).forEach(function (f) { setPri(f, p); });
};
var makeTaskSignal = function (sig, p) {
    Object.setPrototypeOf(sig, TaskSignal.prototype);
    SIG.set(sig, { priority: p, followers: [] });
    return sig;
};
(function () {
    var g = function () { if (!SIG.has(this)) throw TE('Illegal invocation'); return priorityOf(this); };
    Object.defineProperty(g, 'name', { value: 'get priority' });
    Object.defineProperty(TaskSignal.prototype, 'priority', { get: g, enumerable: true, configurable: true });
    var key = Symbol('onprioritychange');
    var hg = function () { if (!SIG.has(this)) throw TE('Illegal invocation'); return this[key] || null; };
    var hs = function (f) {
        if (!SIG.has(this)) throw TE('Illegal invocation');
        var old = this[key];
        if (old && old.__tsL) this.removeEventListener('prioritychange', old.__tsL);
        if (typeof f === 'function') {
            var self = this, l = function (e) { return f.call(self, e); };
            try { Object.defineProperty(f, '__tsL', { value: l, configurable: true }); } catch (e) { }
            this[key] = f;
            this.addEventListener('prioritychange', l);
        } else this[key] = null;
    };
    Object.defineProperty(hg, 'name', { value: 'get onprioritychange' });
    Object.defineProperty(hs, 'name', { value: 'set onprioritychange' });
    Object.defineProperty(TaskSignal.prototype, 'onprioritychange', { get: hg, set: hs, enumerable: true, configurable: true });
    var anyf = function any(signals, init) {
        if (arguments.length < 1) throw TE("Failed to execute 'any' on 'TaskSignal': 1 argument required, but only 0 present.");
        var list = Array.from(signals);
        var o = init === undefined || init === null ? {} : init;
        if (!isObj(o)) throw TE("Failed to execute 'any' on 'TaskSignal': The provided value is not of type 'TaskSignalAnyInit'.");
        var p = o.priority === undefined ? 'user-visible' : o.priority, src = null;
        if (isObj(p) && SIG.has(p)) src = p;
        else p = pri(p, 'priority');
        var s = makeTaskSignal(global.AbortSignal.any(list), src ? priorityOf(src) : p);
        if (src) SIG.get(src).followers.push(s);
        return s;
    };
    Object.defineProperty(anyf, 'length', { value: 1 });
    Object.defineProperty(TaskSignal, 'any', { value: anyf, writable: true, enumerable: true, configurable: true });
})();

/* ================================================================ TaskController */
var CTL = new WeakMap();
var TaskController = function (init) {
    if (!new.target) throw TE("Failed to construct 'TaskController': Please use the 'new' operator");
    var o = init === undefined || init === null ? {} : init;
    if (!isObj(o)) throw TE("Failed to construct 'TaskController': The provided value is not of type 'TaskControllerInit'.");
    var p = o.priority === undefined ? 'user-visible' : pri(o.priority, 'priority');
    var self = Reflect.construct(global.AbortController, [], new.target);
    makeTaskSignal(self.signal, p);
    CTL.set(self, { changing: false });
    return self;
};
iface('TaskController', TaskController, global.AbortController);
method(TaskController.prototype, 'setPriority', 1, function setPriority(priority) {
    var c = CTL.get(this);
    if (!c) throw TE('Illegal invocation');
    if (arguments.length < 1) throw TE("Failed to execute 'setPriority' on 'TaskController': 1 argument required, but only 0 present.");
    var p = pri(priority, 'priority');
    if (c.changing) throw DE('NotAllowedError', "Failed to execute 'setPriority' on 'TaskController': The priority is already being changed.");
    var sig = this.signal;
    if (priorityOf(sig) === p) return;
    c.changing = true;
    try { setPri(sig, p); } finally { c.changing = false; }
});

/* ================================================================ Scheduler */
var queue = [], seq = 0, pumping = false;
var rank = function (t) {
    var p = t.fixed || (t.signal && SIG.has(t.signal) ? priorityOf(t.signal) : 'user-visible');
    return PRIS.indexOf(p) * 2 + (t.cont ? 0 : 1);
};
var pump = function () {
    if (pumping || !queue.length) return;
    pumping = true;
    global.setTimeout(function () {
        pumping = false;
        if (!queue.length) return;
        var best = 0;
        for (var i = 1; i < queue.length; i++) {
            var a = rank(queue[i]), b = rank(queue[best]);
            if (a < b || (a === b && queue[i].seq < queue[best].seq)) best = i;
        }
        var t = queue.splice(best, 1)[0];
        t.run();
        pump();
    }, 0);
};
var enqueue = function (t) { t.seq = ++seq; queue.push(t); pump(); };
var Scheduler = function () { throw TE("Failed to construct 'Scheduler': Illegal constructor"); };
iface('Scheduler', Scheduler, null);
var SCH = new WeakSet();
/* (a task's scheduling state, what a yield inherits: its fixed priority or the signal its priority follows, and its
 * abort signal.  It is the continuation-preserved value while the task's callback runs (__cyberSetCont, quickjs.c),
 * so the promise jobs it makes carry it: a yield after an await inherits it too) */
var STATES = new WeakSet();
var setCont = typeof global.__cyberSetCont === 'function' ? global.__cyberSetCont : null;
var getCont = typeof global.__cyberGetCont === 'function' ? global.__cyberGetCont : null;
var current = null;     /* (where there is no continuation value: the task running) */
var stateNow = function () {
    if (getCont) { var v = getCont(); return v !== undefined && STATES.has(v) ? v : null; }
    return current;
};
var runWith = function (st, f) {
    var prev = current;
    current = st;
    if (setCont) setCont(st);
    try { return f(); } finally { current = prev; if (setCont) setCont(undefined); }
};
/* (another task's callbacks, a requestIdleCallback one's, run with a state of their own: __cyberSchedRunWith) */
Object.defineProperty(global, '__cyberSchedRunWith', { configurable: true, value: function (priority, f) {
    var st = { fixed: priority, signal: null };
    STATES.add(st);
    return runWith(st, f);
} });
method(Scheduler.prototype, 'postTask', 1, function postTask(callback, options) {
    if (!SCH.has(this)) return P.reject(TE('Illegal invocation'));
    if (arguments.length < 1) return P.reject(TE("Failed to execute 'postTask' on 'Scheduler': 1 argument required, but only 0 present."));
    if (typeof callback !== 'function') return P.reject(TE("Failed to execute 'postTask' on 'Scheduler': parameter 1 is not of type 'Function'."));
    var o = options === undefined || options === null ? {} : options;
    if (!isObj(o)) return P.reject(TE("Failed to execute 'postTask' on 'Scheduler': The provided value is not of type 'SchedulerPostTaskOptions'."));
    var delay = o.delay, priority = o.priority, signal = o.signal;
    var d = 0;
    try {
        if (delay !== undefined) {
            d = Number(delay);
            if (!isFinite(d) || d < 0 || d > Number.MAX_SAFE_INTEGER) throw TE("Failed to read the 'delay' property: Value is outside the 'unsigned long long' value range.");
            d = Math.floor(d);
        }
        if (priority !== undefined) priority = pri(priority, 'priority');
        if (signal !== undefined && !(signal instanceof global.AbortSignal)) throw TE("Failed to read the 'signal' property: The provided value is not of type 'AbortSignal'.");
    } catch (e) { return P.reject(e); }
    if (signal && signal.aborted) return P.reject(signal.reason);
    return new P(function (res, rej) {
        var t = { fixed: priority || null, signal: signal || null, cont: false, done: false };
        /* (aborted before it runs or while its callback runs: the result rejected) */
        var onAbort = function () {
            if (t.done && !t.running) return;
            var i = queue.indexOf(t);
            if (i >= 0) queue.splice(i, 1);
            if (t.timer) global.clearTimeout(t.timer);
            t.done = true;
            rej(signal.reason);
        };
        t.run = function () {
            if (t.done) return;
            t.done = true;
            t.running = true;
            var st = { fixed: t.fixed, signal: t.signal };
            STATES.add(st);
            var r, threw = false, err;
            runWith(st, function () { try { r = callback.call(undefined); } catch (e) { threw = true; err = e; } });
            t.running = false;
            if (signal) signal.removeEventListener('abort', onAbort);
            if (threw) rej(err); else res(r);
        };
        if (signal) signal.addEventListener('abort', onAbort);
        /* (not before the delay has passed by performance.now(): a timer a fraction of a millisecond early is armed again) */
        if (d > 0) {
            var due = global.performance ? global.performance.now() + d : 0;
            var arm = function (ms) {
                t.timer = global.setTimeout(function () {
                    t.timer = 0;
                    if (t.done) return;
                    var left = due ? due - global.performance.now() : 0;
                    if (left > 0) arm(Math.ceil(left)); else enqueue(t);
                }, ms);
            };
            arm(d);
        }
        else enqueue(t);
    });
});
method(Scheduler.prototype, 'yield', 0, function () {
    if (!SCH.has(this)) return P.reject(TE('Illegal invocation'));
    var inh = stateNow();
    var signal = inh ? inh.signal : null;
    if (signal && signal.aborted) return P.reject(signal.reason);
    return new P(function (res, rej) {
        var t = { fixed: inh ? inh.fixed || (signal && SIG.has(signal) ? null : 'user-visible') : 'user-visible', signal: signal, cont: true, done: false };
        var onAbort = function () {
            if (t.done) return;
            t.done = true;
            var i = queue.indexOf(t);
            if (i >= 0) queue.splice(i, 1);
            rej(signal.reason);
        };
        t.run = function () { if (t.done) return; t.done = true; if (signal) signal.removeEventListener('abort', onAbort); res(undefined); };
        if (signal) signal.addEventListener('abort', onAbort);
        enqueue(t);
    });
});
Object.defineProperty(Scheduler.prototype.yield, 'name', { value: 'yield' });
var sch = Object.create(Scheduler.prototype);
SCH.add(sch);
/* ([Replaceable]: a setter that puts an own data property in place) */
var gs = function () { return sch; };
Object.defineProperty(gs, 'name', { value: 'get scheduler' });
var ss = function (v) { Object.defineProperty(global, 'scheduler', { value: v, writable: true, enumerable: true, configurable: true }); };
Object.defineProperty(ss, 'name', { value: 'set scheduler' });
Object.defineProperty(global, 'scheduler', { get: gs, set: ss, enumerable: true, configurable: true });
})(typeof globalThis !== 'undefined' ? globalThis : this, typeof window !== 'undefined' ? window : undefined);
