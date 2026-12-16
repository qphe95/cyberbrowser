// T2's inlining of small read-only callees (t2_inline_call in quickjs_t2.c):
// each caller is warmed until T2 compiles it with the callee inline, then
// called in the ways the inlined body's guards must catch (another callee,
// another shape, a primitive, a throw, both sides of each branch).  Output
// must match the interpreter's.
var out = [];
function T(name, f) {
    var r;
    try { r = f(); } catch (e) { r = 'threw ' + e.name + ': ' + e.message; }
    out.push(name + ': ' + JSON.stringify(r));
}
var N = 3000;

T('or-of-fields', function () {
    var Nj = function (a) { return a.live || a.consumers !== void 0; };
    function use(a) { return Nj(a) ? 1 : 0; }
    var o1 = { live: false, consumers: undefined }, o2 = { live: true, consumers: undefined },
        o3 = { live: false, consumers: [] }, s = 0;
    for (var i = 0; i < N; i++) s += use(o1) + use(o2) + use(o3);
    var odd = { consumers: 1, live: 0 };            /* another shape */
    var r = [s, use(odd), use({ live: 'x' })];
    try { use(null); } catch (e) { r.push(e.name); }
    try { use(undefined); } catch (e) { r.push(e.name); }
    r.push(use(5));                                 /* a primitive: no fields */
    return r;
});

T('if-return-undef', function () {
    var C = function (a, v) { if (a) return a.x; };
    function use(a) { return C(a, 0); }
    var o = { x: 7 }, s = 0, u = 0;
    for (var i = 0; i < N; i++) { s += use(o); if (use(i & 1 ? o : null) === undefined) u++; }
    return [s, u, use(0), use(''), use({ y: 1, x: 2 }), use({ x: 'k' })];
});

T('callee-changes', function () {
    var f = function (a) { return a.v; };
    var g = function (a) { return a.v + 1; };
    var h = f;
    function use(a) { return h(a); }
    var o = { v: 3 }, s = 0;
    for (var i = 0; i < N; i++) s += use(o);
    h = g;
    var r = [s, use(o)];
    h = function () { throw new TypeError('nope'); };
    try { use(o); } catch (e) { r.push(e.message); }
    h = 5;
    try { use(o); } catch (e) { r.push(e.name); }
    return r;
});

T('locals-args-consts', function () {
    var k = function (a, b, c) { var t = a; if (b === c) t = b; return t === 'same' ? null : t; };
    function use(x, y, z) { return k(x, y, z); }
    var s = 0, n = 0;
    for (var i = 0; i < N; i++) { if (use(i, 1, 2) === i) s++; if (use(i, 'same', 'same') === null) n++; }
    return [s, n, use(1, 2), use(), use('a', undefined, undefined), use(1.5, 2, 2)];
});

T('method-calls-and-empty', function () {
    var obj = { m: function (a) { return a.z === 1; }, e: () => {} };
    function use(a) { obj.e(a); return obj.m(a); }
    var o = { z: 1 }, p = { z: 2 }, s = 0;
    for (var i = 0; i < N; i++) s += use(o) + use(p);
    obj.m = function (a) { return 'swapped'; };
    return [s, use(o), use(p)];
});

T('not-and-strict', function () {
    var f = function (a, b) { return !a ? b : a === b; };
    function use(a, b) { return f(a, b); }
    var t = 0, r = [];
    for (var i = 0; i < N; i++) { if (use(i % 3, i % 3) === true) t++; if (use(0, 'b') === 'b') t++; }
    r.push(t, use(null, 1), use('', 0), use(NaN, NaN), use(1, '1'), use(1.5, 1.5));
    return r;
});

T('getter-not-inlined', function () {
    var cnt = 0;
    var f = function (a) { return a.g; };
    function use(a) { return f(a); }
    var o = { get g() { cnt++; return 4; } }, s = 0;
    for (var i = 0; i < N; i++) s += use(o);
    return [s, cnt];
});

T('closure-this-elem', function () {
    var key = { name: 'k' }, cfg = { live: true };
    var C = function (a, v) { if (a) return a[v.name]; };
    var flag = function () { return cfg.live; };
    var obj = { v: 5, get: function () { return this.v; } };
    let late = 1;
    var tdz = function () { return late2; };
    let late2 = 9;
    function use(a) { return C(a, key); }
    function f2() { return flag(); }
    function m(o) { return o.get(); }
    var s = 0, o = { k: 2 }, t = 0;
    for (var i = 0; i < N; i++) { s += use(o) + (f2() ? 1 : 0) + m(obj) + tdz(); if (use(null) === undefined) t++; }
    var r = [s, t];
    cfg.live = false; r.push(f2());
    cfg = 7; r.push(f2());
    r.push(use({ k: 'own' }), use(Object.create({ k: 'proto' })), use([1, 2]));
    var ga = { get k() { return 'getter'; } }; r.push(use(ga));
    var px = new Proxy({}, { get: function () { return 'proxy'; } }); r.push(use(px));
    key = { name: 'z' }; r.push(use({ z: 'newkey' }));
    key = { name: 1 }; r.push(use({ 1: 'num' }));
    r.push(m({ v: 'other', get: obj.get }), m({ get: function () { return 'm2'; } }));
    r.push(obj.get.call(3) === undefined);
    return r;
});

T('cold-field-paths', function () {
    /* (reads on a branch the warm calls never take: inlined as reads made only on that path) */
    var g = function (x, on) { return on ? x.a + x.b : 0; };
    var h = function (x) { return x ? x.p : -1; };
    var h2 = function (x) { return x && x.q ? x.q.r : 'none'; };
    function use(x, on) { return g(x, on); }
    function useh(x) { return h(x); }
    function useh2(x) { return h2(x); }
    var s = 0, o = { a: 1, b: 2 };
    for (var i = 0; i < N; i++) { s += use(undefined, false) + use(o, false) + useh(undefined) + (useh2(null) === 'none' ? 1 : 0); }
    var r = [s];
    r.push(use(o, true), use({ b: 5, a: 4 }, true), use(Object.create({ a: 10, b: 20 }), true));
    r.push(use({ get a() { r.push('getter ran'); return 7; }, b: 1 }, true));
    r.push(use(new Proxy({}, { get: function (t, k) { return k === 'a' ? 100 : 1; } }), true));
    r.push(use('str', true), use(5, true));
    try { use(undefined, true); } catch (e) { r.push(e.name); }
    try { use(null, true); } catch (e) { r.push(e.name); }
    r.push(useh({ p: 'P' }), useh(Object.create({ p: 'proto P' })), useh({}), useh(0), useh('s'));
    r.push(useh2({ q: { r: 'deep' } }), useh2({ q: 0 }), useh2({ get q() { return { r: 'via getter' }; } }));
    var arr = [1, 2, 3]; arr.p = 'arr'; r.push(useh(arr));
    r.push(useh(function () {}), useh({ p: undefined }));
    return r;
});

console.error('JITTEST-BEGIN');
for (var i = 0; i < out.length; i++) console.error(out[i]);
console.error('JITTEST-END');
