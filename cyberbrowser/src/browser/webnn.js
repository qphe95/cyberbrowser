/*
 * webnn.js - the Web Neural Network API (W3C WebNN), on the CPU: navigator.ml,
 * MLContext (its opSupportLimits the specification's required data types and
 * ranks, tensors, dispatch), MLGraphBuilder (each operation's validation and
 * shape inference) and MLGraph, whose operations run here, in script, on
 * float64 values rounded to the operand's data type at each operation's
 * output.  Installed by platform_api_install (fn(global, window)), in
 * windows and dedicated workers.
 */
(function (global, win) {
'use strict';
if (typeof global.MLGraphBuilder === 'function') return;

/* ================================================================ data types */
/* (each operation's required data types (indexes into TYPE_NAMES) and ranks, WebNN "opSupportLimits" minimums) */
/* (each op's operands: the data types (indexes of TYPE_NAMES) and ranks it takes, WebNN "MLOpSupportLimits": the required ones) */
var LIMITS = {
    argMin: { "input": [[0,1,2], 1, 5], "output": [[2], 0, 5] },
    argMax: { "input": [[0,1,2], 1, 5], "output": [[2], 0, 5] },
    batchNormalization: { "input": [[0,1], 3, 5], "mean": [[0,1], 1, 1], "variance": [[0,1], 1, 1], "scale": [[0,1], 1, 1], "bias": [[0,1], 1, 1], "output": [[0,1], 3, 5] },
    cast: { "input": [[0,1,2,3,4], 0, 5], "output": [[0,1,2,3,4], 0, 5] },
    clamp: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    concat: { "inputs": [[0,1,2], 1, 5], "output": [[0,1,2], 1, 5] },
    conv2d: { "input": [[0,1], 4, 4], "filter": [[0,1], 4, 4], "bias": [[0,1], 1, 1], "output": [[0,1], 4, 4] },
    convTranspose2d: { "input": [[0,1], 4, 4], "filter": [[0,1], 4, 4], "bias": [[0,1], 1, 1], "output": [[0,1], 4, 4] },
    cumulativeSum: { "input": [[0,1,2], 1, 5], "output": [[0,1,2], 1, 5] },
    add: { "a": [[0,1,2], 0, 5], "b": [[0,1,2], 0, 5], "output": [[0,1,2], 0, 5] },
    sub: { "a": [[0,1,2], 0, 5], "b": [[0,1,2], 0, 5], "output": [[0,1,2], 0, 5] },
    mul: { "a": [[0,1,2], 0, 5], "b": [[0,1,2], 0, 5], "output": [[0,1,2], 0, 5] },
    div: { "a": [[0,1,2], 0, 5], "b": [[0,1,2], 0, 5], "output": [[0,1,2], 0, 5] },
    max: { "a": [[0,1,2], 0, 5], "b": [[0,1,2], 0, 5], "output": [[0,1,2], 0, 5] },
    min: { "a": [[0,1,2], 0, 5], "b": [[0,1,2], 0, 5], "output": [[0,1,2], 0, 5] },
    pow: { "a": [[0,1,2], 0, 5], "b": [[0,1,2], 0, 5], "output": [[0,1,2], 0, 5] },
    equal: { "a": [[0,1,2], 0, 5], "b": [[0,1,2], 0, 5], "output": [[4], 0, 5] },
    notEqual: { "a": [[0,1,2], 0, 5], "b": [[0,1,2], 0, 5], "output": [[4], 0, 5] },
    greater: { "a": [[0,1,2], 0, 5], "b": [[0,1,2], 0, 5], "output": [[4], 0, 5] },
    greaterOrEqual: { "a": [[0,1,2], 0, 5], "b": [[0,1,2], 0, 5], "output": [[4], 0, 5] },
    lesser: { "a": [[0,1,2], 0, 5], "b": [[0,1,2], 0, 5], "output": [[4], 0, 5] },
    lesserOrEqual: { "a": [[0,1,2], 0, 5], "b": [[0,1,2], 0, 5], "output": [[4], 0, 5] },
    logicalNot: { "a": [[4], 0, 5], "output": [[4], 0, 5] },
    logicalAnd: { "a": [[4], 0, 5], "b": [[4], 0, 5], "output": [[4], 0, 5] },
    logicalOr: { "a": [[4], 0, 5], "b": [[4], 0, 5], "output": [[4], 0, 5] },
    logicalXor: { "a": [[4], 0, 5], "b": [[4], 0, 5], "output": [[4], 0, 5] },
    isNaN: { "a": [[0,1], 0, 5], "output": [[4], 0, 5] },
    isInfinite: { "a": [[0,1], 0, 5], "output": [[4], 0, 5] },
    abs: { "input": [[0,1,2], 0, 5], "output": [[0,1,2], 0, 5] },
    neg: { "input": [[0,1,2], 0, 5], "output": [[0,1,2], 0, 5] },
    ceil: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    cos: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    erf: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    exp: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    floor: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    log: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    reciprocal: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    roundEven: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    sin: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    sqrt: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    tan: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    identity: { "input": [[0,1,2], 0, 5], "output": [[0,1,2], 0, 5] },
    sign: { "input": [[0,1,2], 0, 5], "output": [[0,1,2], 0, 5] },
    dequantizeLinear: { "input": [[4,3], 0, 5], "scale": [[0,1], 0, 5], "zeroPoint": [[4,3,2], 0, 5], "output": [[0,1], 0, 5] },
    quantizeLinear: { "input": [[0,1], 0, 5], "scale": [[0,1], 0, 5], "zeroPoint": [[4,3], 0, 5], "output": [[4,3], 0, 5] },
    elu: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    expand: { "input": [[0,1,2], 0, 5], "output": [[0,1,2], 0, 5] },
    gather: { "input": [[0,1,2,3,4], 1, 5], "indices": [[2], 0, 5], "output": [[0,1,2,3,4], 0, 5] },
    gatherElements: { "input": [[0,1,2], 1, 5], "indices": [[2], 1, 5], "output": [[0,1,2], 1, 5] },
    gatherND: { "input": [[0,1,2,3,4], 1, 5], "indices": [[2], 1, 5], "output": [[0,1,2,3,4], 0, 5] },
    gelu: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    gemm: { "a": [[0,1], 2, 2], "b": [[0,1], 2, 2], "c": [[0,1], 0, 2], "output": [[0,1], 2, 2] },
    gru: { "input": [[0,1], 3, 3], "weight": [[0,1], 3, 3], "recurrentWeight": [[0,1], 3, 3], "bias": [[0,1], 2, 2], "recurrentBias": [[0,1], 2, 2], "initialHiddenState": [[0,1], 3, 3], "output0": [[0,1], 3, 3], "output1": [[0,1], 4, 4] },
    gruCell: { "input": [[0,1], 2, 2], "weight": [[0,1], 2, 2], "recurrentWeight": [[0,1], 2, 2], "hiddenState": [[0,1], 2, 2], "bias": [[0,1], 1, 1], "recurrentBias": [[0,1], 1, 1], "output": [[0,1], 2, 2] },
    hardSigmoid: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    hardSwish: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    instanceNormalization: { "input": [[0,1], 4, 4], "scale": [[0,1], 1, 1], "bias": [[0,1], 1, 1], "output": [[0,1], 4, 4] },
    layerNormalization: { "input": [[0,1], 0, 5], "scale": [[0,1], 0, 5], "bias": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    leakyRelu: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    linear: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    lstm: { "input": [[0,1], 3, 3], "weight": [[0,1], 3, 3], "recurrentWeight": [[0,1], 3, 3], "bias": [[0,1], 2, 2], "recurrentBias": [[0,1], 2, 2], "peepholeWeight": [[0,1], 2, 2], "initialHiddenState": [[0,1], 3, 3], "initialCellState": [[0,1], 3, 3], "output0": [[0,1], 3, 3], "output1": [[0,1], 3, 3], "output2": [[0,1], 4, 4] },
    lstmCell: { "input": [[0,1], 2, 2], "weight": [[0,1], 2, 2], "recurrentWeight": [[0,1], 2, 2], "hiddenState": [[0,1], 2, 2], "cellState": [[0,1], 2, 2], "bias": [[0,1], 1, 1], "recurrentBias": [[0,1], 1, 1], "peepholeWeight": [[0,1], 1, 1], "output0": [[0,1], 2, 2], "output1": [[0,1], 2, 2] },
    matmul: { "a": [[0,1], 2, 5], "b": [[0,1], 2, 5], "output": [[0,1], 2, 5] },
    pad: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    averagePool2d: { "input": [[0,1], 4, 4], "output": [[0,1], 4, 4] },
    l2Pool2d: { "input": [[0,1], 4, 4], "output": [[0,1], 4, 4] },
    maxPool2d: { "input": [[0,1], 4, 4], "output": [[0,1], 4, 4] },
    prelu: { "input": [[0,1], 0, 5], "slope": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    reduceL1: { "input": [[0,1,2], 0, 5], "output": [[0,1,2], 0, 5] },
    reduceSum: { "input": [[0,1,2], 0, 5], "output": [[0,1,2], 0, 5] },
    reduceSumSquare: { "input": [[0,1,2], 0, 5], "output": [[0,1,2], 0, 5] },
    reduceL2: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    reduceLogSum: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    reduceLogSumExp: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    reduceMean: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    reduceMax: { "input": [[0,1,2], 0, 5], "output": [[0,1,2], 0, 5] },
    reduceMin: { "input": [[0,1,2], 0, 5], "output": [[0,1,2], 0, 5] },
    reduceProduct: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    relu: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    resample2d: { "input": [[0,1], 4, 4], "output": [[0,1], 4, 4] },
    reshape: { "input": [[0,1,2,3,4], 0, 5], "output": [[0,1,2,3,4], 0, 5] },
    reverse: { "input": [[0,1,2], 0, 5], "output": [[0,1,2], 0, 5] },
    scatterElements: { "input": [[0,1,2], 1, 5], "indices": [[2], 1, 5], "updates": [[0,1,2], 1, 5], "output": [[0,1,2], 1, 5] },
    scatterND: { "input": [[0,1,2], 1, 5], "indices": [[2], 1, 5], "updates": [[0,1,2], 0, 5], "output": [[0,1,2], 1, 5] },
    sigmoid: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    slice: { "input": [[0,1,2,3,4], 0, 5], "output": [[0,1,2,3,4], 0, 5] },
    softmax: { "input": [[0,1], 1, 5], "output": [[0,1], 1, 5] },
    softplus: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    softsign: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    split: { "input": [[0,1,2], 1, 5], "outputs": [[0,1,2], 1, 5] },
    tanh: { "input": [[0,1], 0, 5], "output": [[0,1], 0, 5] },
    tile: { "input": [[0,1,2], 0, 5], "output": [[0,1,2], 0, 5] },
    transpose: { "input": [[0,1,2], 0, 5], "output": [[0,1,2], 0, 5] },
    triangular: { "input": [[0,1], 2, 5], "output": [[0,1], 2, 5] },
    where: { "condition": [[4], 0, 5], "trueValue": [[0,1,2], 0, 5], "falseValue": [[0,1,2], 0, 5], "output": [[0,1,2], 0, 5] },
};

function widen(op, key, types, maxRank) {
    var l = LIMITS[op] && LIMITS[op][key];
    if (!l) return;
    types.forEach(function (t) { if (l[0].indexOf(t) < 0) l[0].push(t); });
    if (maxRank) l[2] = Math.max(l[2], maxRank);
}
var TYPE_NAMES = ['float32', 'float16', 'int32', 'int8', 'uint8', 'uint32', 'int64', 'uint64'];
var GLOBAL_TYPES = ['float32', 'float16', 'int32', 'uint32', 'int64', 'uint64', 'int8', 'uint8'];
var ALL_TYPES = ['float32', 'float16', 'int32', 'uint32', 'int64', 'uint64', 'int8', 'uint8', 'int4', 'uint4'];
var BYTES = { float32: 4, float16: 2, int32: 4, uint32: 4, int64: 8, uint64: 8, int8: 1, uint8: 1 };
var MAX_BYTES = 2147483648;     /* (maxTensorByteLength) */
var MAX_RANK = 8;
var FT = { float32: true, float16: true };

/* ---- float16 ---- */
var f32b = new Float32Array(1), u32b = new Uint32Array(f32b.buffer);
function f16ToNum(h) {
    var s = h & 0x8000 ? -1 : 1, e = (h >> 10) & 31, m = h & 1023;
    if (e === 0) return s * m * Math.pow(2, -24);
    if (e === 31) return m ? NaN : s * Infinity;
    return s * (1 + m / 1024) * Math.pow(2, e - 15);
}
function numToF16(v) {
    if (Number.isNaN(v)) return 0x7e00;
    var s = v < 0 || (v === 0 && 1 / v < 0) ? 0x8000 : 0;
    var a = Math.abs(v);
    if (a === Infinity) return s | 0x7c00;
    if (a >= 65520) return s | 0x7c00;
    if (a < Math.pow(2, -25)) return s;          /* (to zero; ties to even: 2^-25 itself rounds to 0) */
    var e = Math.floor(Math.log2(a));
    if (Math.pow(2, e) > a) e--;
    if (Math.pow(2, e + 1) <= a) e++;
    var m, r;
    if (e < -14) {                               /* (subnormal: units of 2^-24) */
        r = a / Math.pow(2, -24);
        m = Math.round(r);
        if (Math.abs(r - Math.floor(r) - 0.5) < 1e-12 && Math.floor(r) % 2 === 0) m = Math.floor(r);
        return s | m;
    }
    r = (a / Math.pow(2, e) - 1) * 1024;
    m = Math.floor(r);
    var frac = r - m;
    if (frac > 0.5 || (frac === 0.5 && (m & 1))) m++;
    if (m === 1024) { m = 0; e++; }
    if (e > 15) return s | 0x7c00;
    return s | ((e + 15) << 10) | m;
}
function roundTo(type, v) {
    switch (type) {
    case 'float32': return Math.fround(v);
    case 'float16': return f16ToNum(numToF16(v));
    case 'int32': return v | 0;
    case 'int8': return (v << 24) >> 24;
    case 'uint8': return v & 255;
    case 'uint32': return v >>> 0;
    }
    return v;
}
/* (an integer type's value from a number: toward zero, wrapping as the type) */
function toInt(type, v) {
    if (!isFinite(v)) v = 0;
    v = v < 0 ? Math.ceil(v) : Math.floor(v);
    return roundTo(type, v);
}
/* the numbers of a buffer of `type` */
function readNumbers(type, bytes, n) {
    var out = new Float64Array(n), i, dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    switch (type) {
    case 'float32': for (i = 0; i < n; i++) out[i] = dv.getFloat32(i * 4, true); break;
    case 'float16': for (i = 0; i < n; i++) out[i] = f16ToNum(dv.getUint16(i * 2, true)); break;
    case 'int32': for (i = 0; i < n; i++) out[i] = dv.getInt32(i * 4, true); break;
    case 'uint32': for (i = 0; i < n; i++) out[i] = dv.getUint32(i * 4, true); break;
    case 'int8': for (i = 0; i < n; i++) out[i] = dv.getInt8(i); break;
    case 'uint8': for (i = 0; i < n; i++) out[i] = dv.getUint8(i); break;
    case 'int64': for (i = 0; i < n; i++) out[i] = Number(dv.getBigInt64(i * 8, true)); break;
    case 'uint64': for (i = 0; i < n; i++) out[i] = Number(dv.getBigUint64(i * 8, true)); break;
    }
    return out;
}
function writeNumbers(type, nums, bytes) {
    var dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength), i, n = nums.length;
    switch (type) {
    case 'float32': for (i = 0; i < n; i++) dv.setFloat32(i * 4, nums[i], true); break;
    case 'float16': for (i = 0; i < n; i++) dv.setUint16(i * 2, numToF16(nums[i]), true); break;
    case 'int32': for (i = 0; i < n; i++) dv.setInt32(i * 4, toInt('int32', nums[i]), true); break;
    case 'uint32': for (i = 0; i < n; i++) dv.setUint32(i * 4, toInt('uint32', nums[i]), true); break;
    case 'int8': for (i = 0; i < n; i++) dv.setInt8(i, toInt('int8', nums[i])); break;
    case 'uint8': for (i = 0; i < n; i++) dv.setUint8(i, toInt('uint8', nums[i])); break;
    case 'int64': for (i = 0; i < n; i++) dv.setBigInt64(i * 8, BigInt(Math.trunc(nums[i]) || 0), true); break;
    case 'uint64': for (i = 0; i < n; i++) dv.setBigUint64(i * 8, BigInt(Math.max(0, Math.trunc(nums[i]) || 0)), true); break;
    }
}
function viewBytes(v) {
    if (v instanceof ArrayBuffer || (typeof SharedArrayBuffer === 'function' && v instanceof SharedArrayBuffer)) return new Uint8Array(v);
    if (ArrayBuffer.isView(v)) return new Uint8Array(v.buffer, v.byteOffset, v.byteLength);
    return null;
}
function sizeOf(shape) { var n = 1; for (var i = 0; i < shape.length; i++) n *= shape[i]; return n; }

['gather', 'gatherElements', 'gatherND', 'scatterElements', 'scatterND'].forEach(function (op) { widen(op, 'indices', [5, 6]); });
['argMin', 'argMax'].forEach(function (op) { widen(op, 'input', [3, 4, 5, 6, 7]); widen(op, 'output', [6]); });
widen('maxPool2d', 'input', [2, 3, 4, 5]); widen('maxPool2d', 'output', [2, 3, 4, 5]);
['input', 'scale', 'bias', 'output'].forEach(function (k) { widen('layerNormalization', k, [], 8); });
widen('dequantizeLinear', 'input', [2]);
widen('tile', 'input', [3, 4, 5, 6, 7]); widen('tile', 'output', [3, 4, 5, 6, 7]); widen('dequantizeLinear', 'zeroPoint', [2]);

/* ================================================================ errors, conversions */
function TE(m) { return new TypeError(m); }
function DE(name, m) { return new global.DOMException(m, name); }
function isObj(x) { return x !== null && (typeof x === 'object' || typeof x === 'function'); }
function labelOf(opts) { return opts && opts.label !== undefined && opts.label !== null ? String(opts.label) : ''; }
/* (a builder method's TypeError: its label in [] for the page to find it by, WebNN "MLOperatorOptions") */
function bad(opts, op, msg) {
    var l = labelOf(opts);
    return TE((l ? '[' + l + '] ' : '') + "Failed to execute '" + op + "' on 'MLGraphBuilder': " + msg);
}
function ulong(v, what) {
    var x = Number(v);
    if (typeof v === 'bigint' || typeof v === 'symbol') throw TE(what + ' is not a number.');
    if (!isFinite(x)) throw TE(what + ' is not a finite number.');
    x = x < 0 ? Math.ceil(x) : Math.floor(x);
    if (x < 0 || x > 4294967295) throw TE(what + ' is outside the range of unsigned long.');
    return x;
}
function ulongSeq(v, what) {
    if (!isObj(v) || typeof v[Symbol.iterator] !== 'function') throw TE(what + ' is not a sequence.');
    return Array.from(v).map(function (x) { return ulong(x, what); });
}
function longSeq(v, what) {
    if (!isObj(v) || typeof v[Symbol.iterator] !== 'function') throw TE(what + ' is not a sequence.');
    return Array.from(v).map(function (x) {
        var n = Number(x);
        if (typeof x === 'bigint' || !isFinite(n)) throw TE(what + ' holds a non-finite value.');
        n = n < 0 ? Math.ceil(n) : Math.floor(n);
        if (n < -2147483648 || n > 2147483647) throw TE(what + ' is outside the range of long.');
        return n;
    });
}
function floatOpt(v, dflt, what) {
    if (v === undefined) return dflt;
    var x = Number(v);
    if (typeof v === 'bigint' || !isFinite(x)) throw TE(what + ' is not a finite number.');
    return x;
}
function enumOpt(v, list, dflt, what) {
    if (v === undefined) return dflt;
    var s = String(v);
    if (list.indexOf(s) < 0) throw TE("The provided value '" + s + "' is not a valid enum value of type " + what + '.');
    return s;
}
function getters(proto, list) {
    Object.keys(list).forEach(function (k) {
        var f = list[k];
        Object.defineProperty(f, 'name', { value: 'get ' + k });
        Object.defineProperty(proto, k, { get: f, enumerable: true, configurable: true });
    });
}
function methods(proto, list) {
    Object.keys(list).forEach(function (k) {
        var f = list[k];
        Object.defineProperty(f, 'name', { value: k });
        Object.defineProperty(proto, k, { value: f, writable: true, enumerable: true, configurable: true });
    });
}
function tag(C, name) { Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true }); }
function expose(name, C) {
    Object.defineProperty(C, 'name', { value: name, configurable: true });
    Object.defineProperty(C, 'prototype', { writable: false, enumerable: false, configurable: false });
    Object.defineProperty(global, name, { value: C, writable: true, configurable: true });
}
function illegal(name) { return function () { throw TE("Failed to construct '" + name + "': Illegal constructor"); }; }

/* ================================================================ operands */
var OPS = new WeakMap();
var MLOperand = illegal('MLOperand');
getters(MLOperand.prototype, {
    dataType: function () { var s = OPS.get(this); if (!s) throw TE('Illegal invocation'); return s.type; },
    shape: function () { var s = OPS.get(this); if (!s) throw TE('Illegal invocation'); return s.frozen || (s.frozen = Object.freeze(s.shape.slice())); }
});
tag(MLOperand, 'MLOperand');
expose('MLOperand', MLOperand);
/* (an operand: { b builder, type, shape, kind 'input'|'constant'|'op', name, value, node, index }) */
function newOperand(st) { var o = Object.create(MLOperand.prototype); OPS.set(o, st); return o; }
function opState(b, v, opts, op, what) {
    var s = isObj(v) ? OPS.get(v) : null;
    if (!s) throw bad(opts, op, (what || 'input') + ' is not an MLOperand.');
    if (s.b !== b) throw bad(opts, op, (what || 'input') + ' is from another builder.');
    return s;
}

/* ================================================================ descriptors */
function readDescriptor(d, what, allowZero) {
    if (!isObj(d)) throw TE(what + ' is not an MLOperandDescriptor.');
    if (d.dataType === undefined) throw TE(what + ": Failed to read the 'dataType' property: Required member is undefined.");
    var type = String(d.dataType);
    if (ALL_TYPES.indexOf(type) < 0) throw TE(what + ": The provided value '" + type + "' is not a valid enum value of type MLOperandDataType.");
    if (d.shape === undefined) throw TE(what + ": Failed to read the 'shape' property: Required member is undefined.");
    var shape = ulongSeq(d.shape, what + '.shape');
    return { type: type, shape: shape };
}
function checkDescriptor(desc, what, set) {
    if (GLOBAL_TYPES.indexOf(desc.type) < 0) throw TE(what + ': the data type ' + desc.type + ' is not supported.');
    if (desc.shape.length > MAX_RANK) throw TE(what + ': the rank is too large.');
    var n = BYTES[desc.type] || 1;
    for (var i = 0; i < desc.shape.length; i++) {
        if (desc.shape[i] === 0) throw TE(what + ': a dimension is 0.');
        n *= desc.shape[i];
    }
    if (n > MAX_BYTES) throw TE(what + ': the tensor is too large.');
}

/* ================================================================ tensors */
var TS = new WeakMap();
var MLTensor = illegal('MLTensor');
function ts(o) { var s = TS.get(o); if (!s) throw TE('Illegal invocation'); return s; }
getters(MLTensor.prototype, {
    dataType: function () { return ts(this).type; },
    shape: function () { var s = ts(this); return s.frozen || (s.frozen = Object.freeze(s.shape.slice())); },
    readable: function () { return ts(this).readable; },
    writable: function () { return ts(this).writable; },
    constant: function () { return ts(this).constant; }
});
methods(MLTensor.prototype, { destroy: function () { var s = ts(this); s.destroyed = true; s.bytes = null; } });
tag(MLTensor, 'MLTensor');
expose('MLTensor', MLTensor);
function tensorBytes(s) {
    if (!s.bytes) s.bytes = new Uint8Array(sizeOf(s.shape) * (BYTES[s.type] || 1));
    return s.bytes;
}

/* ================================================================ context */
var CX = new WeakMap();
var MLContext = illegal('MLContext');
function cx(o) { var s = CX.get(o); if (!s) throw TE('Illegal invocation'); return s; }
function supportLimits() {
    var all = GLOBAL_TYPES.slice();
    var o = { preferredInputLayout: 'nchw', maxTensorByteLength: MAX_BYTES,
              input: { dataTypes: all.slice(), rankRange: { min: 0, max: MAX_RANK } },
              constant: { dataTypes: all.slice(), rankRange: { min: 0, max: MAX_RANK } },
              output: { dataTypes: all.slice(), rankRange: { min: 0, max: MAX_RANK } } };
    Object.keys(LIMITS).forEach(function (op) {
        var e = {};
        Object.keys(LIMITS[op]).forEach(function (k) {
            var l = LIMITS[op][k];
            e[k] = { dataTypes: l[0].map(function (i) { return TYPE_NAMES[i]; }), rankRange: { min: l[1], max: l[2] } };
        });
        o[op] = e;
    });
    return o;
}
methods(MLContext.prototype, {
    opSupportLimits: function () { cx(this); return supportLimits(); },
    destroy: function () {
        var s = cx(this);
        if (s.destroyed) return;
        s.destroyed = true;
        s.lostResolve({ message: 'The context was destroyed.' });
    },
    createTensor: function (desc) {
        var s;
        try { s = cx(this); } catch (e) { return Promise.reject(e); }
        if (s.destroyed) return Promise.reject(DE('InvalidStateError', 'The context is destroyed.'));
        try {
            var d = readDescriptor(desc, "Failed to execute 'createTensor' on 'MLContext'");
            checkDescriptor(d, "Failed to execute 'createTensor' on 'MLContext'");
            var t = Object.create(MLTensor.prototype);
            TS.set(t, { ctx: this, type: d.type, shape: d.shape, readable: !!desc.readable, writable: !!desc.writable, constant: false, bytes: null, destroyed: false });
            return Promise.resolve(t);
        } catch (e) { return Promise.reject(e); }
    },
    createConstantTensor: function (desc, data) {
        var s;
        try { s = cx(this); } catch (e) { return Promise.reject(e); }
        if (s.destroyed) return Promise.reject(DE('InvalidStateError', 'The context is destroyed.'));
        try {
            var d = readDescriptor(desc, "Failed to execute 'createConstantTensor' on 'MLContext'");
            checkDescriptor(d, "Failed to execute 'createConstantTensor' on 'MLContext'");
            var src = viewBytes(data);
            if (!src) throw TE("Failed to execute 'createConstantTensor' on 'MLContext': data is not an AllowSharedBufferSource.");
            var need = sizeOf(d.shape) * BYTES[d.type];
            if (src.byteLength !== need) throw TE("Failed to execute 'createConstantTensor' on 'MLContext': the data's byte length is not the tensor's.");
            var t = Object.create(MLTensor.prototype);
            TS.set(t, { ctx: this, type: d.type, shape: d.shape, readable: false, writable: false, constant: true, bytes: src.slice(), destroyed: false });
            return Promise.resolve(t);
        } catch (e) { return Promise.reject(e); }
    },
    writeTensor: function (tensor, data) {
        var s = cx(this), t = ts(tensor);
        if (s.destroyed) throw DE('InvalidStateError', "Failed to execute 'writeTensor' on 'MLContext': The context is destroyed.");
        if (t.ctx !== this) throw TE("Failed to execute 'writeTensor' on 'MLContext': The tensor is another context's.");
        if (t.destroyed) throw DE('InvalidStateError', "Failed to execute 'writeTensor' on 'MLContext': The tensor is destroyed.");
        if (!t.writable) throw TE("Failed to execute 'writeTensor' on 'MLContext': The tensor is not writable.");
        var src = viewBytes(data);
        if (!src) throw TE("Failed to execute 'writeTensor' on 'MLContext': data is not an AllowSharedBufferSource.");
        var dst = tensorBytes(t);
        if (src.byteLength !== dst.byteLength) throw TE("Failed to execute 'writeTensor' on 'MLContext': The data's byte length is not the tensor's.");
        dst.set(src);
    },
    readTensor: function (tensor, out) {
        var s, t;
        try { s = cx(this); t = ts(tensor); } catch (e) { return Promise.reject(e); }
        if (s.destroyed) return Promise.reject(DE('InvalidStateError', 'The context is destroyed.'));
        if (t.ctx !== this) return Promise.reject(TE("Failed to execute 'readTensor' on 'MLContext': The tensor is another context's."));
        if (t.destroyed) return Promise.reject(DE('InvalidStateError', 'The tensor is destroyed.'));
        if (!t.readable) return Promise.reject(TE("Failed to execute 'readTensor' on 'MLContext': The tensor is not readable."));
        var what = "Failed to execute 'readTensor' on 'MLContext': ", need = sizeOf(t.shape) * (BYTES[t.type] || 1);
        var check = function () {
            if (out === undefined) return null;
            var dst;
            try { dst = viewBytes(out); } catch (e) { throw TE(what + 'outputData is detached.'); }
            if (!dst) throw TE(what + 'outputData is not a buffer.');
            if (dst.byteLength < need) throw TE(what + (dst.byteLength ? 'outputData is too small.' : 'outputData is detached.'));
            return dst;
        };
        try { check(); } catch (e) { return Promise.reject(e); }
        var snap = tensorBytes(t).slice();
        return new Promise(function (resolve, reject) {
            global.setTimeout(function () {
                try {
                    if (s.destroyed) throw DE('InvalidStateError', what + 'The context is destroyed.');
                    if (t.destroyed) throw DE('InvalidStateError', what + 'The tensor is destroyed.');
                    var src = snap, dst = check();
                    if (!dst) { resolve(src.buffer); return; }
                    dst.set(src);
                    resolve(undefined);
                } catch (e) { reject(e); }
            }, 0);
        });
    },
    dispatch: function (graph, inputs, outputs) {
        var s = cx(this), g = gs(graph);
        if (s.destroyed) throw DE('InvalidStateError', "Failed to execute 'dispatch' on 'MLContext': The context is destroyed.");
        if (g.ctx !== this) throw TE("Failed to execute 'dispatch' on 'MLContext': The graph is another context's.");
        if (g.destroyed) throw DE('InvalidStateError', "Failed to execute 'dispatch' on 'MLContext': The graph is destroyed.");
        var self = this, what = "Failed to execute 'dispatch' on 'MLContext': ";
        var check = function (map, decls, kind) {
            if (!isObj(map)) throw TE(what + kind + ' is not a record.');
            var names = Object.keys(map), seen = [];
            if (names.length !== Object.keys(decls).length) throw TE(what + 'the ' + kind + ' are not the graph\'s.');
            names.forEach(function (n) {
                var d = decls[n];
                if (!d) throw TE(what + "'" + n + "' is not one of the graph's " + kind + '.');
                var t = isObj(map[n]) ? TS.get(map[n]) : null;
                if (!t) throw TE(what + "'" + n + "' is not an MLTensor.");
                if (t.ctx !== self) throw TE(what + "'" + n + "' is another context's tensor.");
                if (t.destroyed) throw TE(what + "'" + n + "' is destroyed.");
                if (t.constant) throw TE(what + "'" + n + "' is a constant tensor.");
                if (t.type !== d.type || t.shape.length !== d.shape.length || t.shape.some(function (x, i) { return x !== d.shape[i]; }))
                    throw TE(what + "'" + n + "' does not match its descriptor.");
                if (seen.indexOf(t) >= 0) throw TE(what + 'a tensor is used twice.');
                seen.push(t);
            });
            return seen;
        };
        var ins = check(inputs, g.inputs, 'inputs'), outs = check(outputs, g.outputs, 'outputs');
        ins.forEach(function (t) { if (outs.indexOf(t) >= 0) throw TE(what + 'a tensor is both an input and an output.'); });
        var vals = {};
        Object.keys(inputs).forEach(function (n) { var t = TS.get(inputs[n]); vals[n] = readNumbers(t.type, tensorBytes(t), sizeOf(t.shape)); });
        var results = runGraph(g, vals);
        Object.keys(outputs).forEach(function (n) {
            var t = TS.get(outputs[n]);
            writeNumbers(t.type, results[n], tensorBytes(t));
        });
    }
});
getters(MLContext.prototype, {
    lost: function () { var s = CX.get(this); return s ? s.lost : Promise.reject(TE('Illegal invocation')); },
    accelerated: function () { cx(this); return false; }
});
tag(MLContext, 'MLContext');
expose('MLContext', MLContext);

function ML() { throw TE("Failed to construct 'ML': Illegal constructor"); }
methods(ML.prototype, {
    createContext: function (options) {
        if (this !== mlObject) return Promise.reject(TE('Illegal invocation'));
        var o = options === undefined || options === null ? {} : options;
        if (!isObj(o) && !(typeof GPUDevice === 'function' && o instanceof global.GPUDevice))
            return Promise.reject(TE("Failed to execute 'createContext' on 'ML': options is not an MLContextOptions."));
        try {
            if (o.deviceType !== undefined) enumOpt(o.deviceType, ['cpu', 'gpu', 'npu'], 'cpu', 'MLDeviceType');
            if (o.powerPreference !== undefined) enumOpt(o.powerPreference, ['default', 'high-performance', 'low-power'], 'default', 'MLPowerPreference');
        } catch (e) { return Promise.reject(e); }
        var c = Object.create(MLContext.prototype), st = { destroyed: false };
        st.lost = new Promise(function (r) { st.lostResolve = r; });
        CX.set(c, st);
        return Promise.resolve(c);
    }
});
tag(ML, 'ML');
expose('ML', ML);
var mlObject = Object.create(ML.prototype);
(function () {
    var N = global.WorkerNavigator && global.navigator instanceof global.WorkerNavigator ? global.WorkerNavigator : global.Navigator;
    var proto = N && N.prototype;
    if (!proto && global.navigator) proto = Object.getPrototypeOf(global.navigator);
    if (!proto) return;
    var get = function () {
        if (!isObj(this) || !(this === global.navigator || proto.isPrototypeOf(this))) throw TE('Illegal invocation');
        return mlObject;
    };
    Object.defineProperty(get, 'name', { value: 'get ml' });
    try { Object.defineProperty(proto, 'ml', { configurable: true, enumerable: true, get: get }); } catch (e) { }
})();

/* ================================================================ graphs */
var GS = new WeakMap();
var MLGraph = illegal('MLGraph');
function gs(o) { var s = GS.get(o); if (!s) throw TE('Illegal invocation'); return s; }
methods(MLGraph.prototype, { destroy: function () { gs(this).destroyed = true; } });
var DEVICES = Object.freeze(['cpu']);
getters(MLGraph.prototype, { devices: function () { gs(this); return DEVICES; } });
tag(MLGraph, 'MLGraph');
expose('MLGraph', MLGraph);
/* (a graph's run: each needed operation's outputs from its inputs' values, in order) */
function runGraph(g, inputVals) {
    var memo = new Map();
    function valueOf(s) {
        if (s.kind === 'input') return inputVals[s.name];
        if (s.kind === 'constant') return s.value;
        if (memo.has(s)) return memo.get(s);
        var node = s.node;
        var args = node.inputs.map(function (x) { return x ? valueOf(x) : null; });
        var res = node.fn(args, node);
        /* (each output rounded to its data type) */
        node.outs.forEach(function (o, i) {
            var v = res[i], t = o.type;
            if (t === 'int64' || t === 'uint64') { for (var k = 0; k < v.length; k++) v[k] = Math.trunc(v[k]) || 0; } else for (var k2 = 0; k2 < v.length; k2++) v[k2] = roundTo(t, v[k2]);
            memo.set(o, v);
        });
        return memo.get(s);
    }
    var out = {};
    Object.keys(g.outputs).forEach(function (n) { out[n] = valueOf(g.outputs[n].state); });
    return out;
}

/* ================================================================ builder */
var BS = new WeakMap();
function bs(o) { var s = BS.get(o); if (!s) throw TE('Illegal invocation'); return s; }
function MLGraphBuilder(context) {
    if (!new.target) throw TE("Failed to construct 'MLGraphBuilder': Please use the 'new' operator.");
    if (arguments.length < 1) throw TE("Failed to construct 'MLGraphBuilder': 1 argument required, but only 0 present.");
    var c = isObj(context) ? CX.get(context) : null;
    if (!c) throw TE("Failed to construct 'MLGraphBuilder': parameter 1 is not of type 'MLContext'.");
    if (c.destroyed) throw DE('InvalidStateError', "Failed to construct 'MLGraphBuilder': The context is destroyed.");
    BS.set(this, { ctx: context, built: false, names: Object.create(null) });
}
tag(MLGraphBuilder, 'MLGraphBuilder');
expose('MLGraphBuilder', MLGraphBuilder);
function live(b, op) {
    var s = bs(b);
    if (s.built) throw DE('InvalidStateError', "Failed to execute '" + op + "' on 'MLGraphBuilder': The graph has been built.");
    if (CX.get(s.ctx).destroyed) throw DE('InvalidStateError', "Failed to execute '" + op + "' on 'MLGraphBuilder': The context is destroyed.");
    return s;
}
/* (an operand's data type and rank against the op's limits for that operand) */
function limit(opts, op, key, s, limOp) {
    var l = LIMITS[limOp || op] && LIMITS[limOp || op][key];
    if (!l) return;
    if (l[0].indexOf(TYPE_NAMES.indexOf(s.type)) < 0) throw bad(opts, op, 'the ' + key + "'s data type " + s.type + ' is not supported.');
    if (s.shape.length < l[1] || s.shape.length > l[2]) throw bad(opts, op, 'the ' + key + "'s rank " + s.shape.length + ' is not supported.');
}
function outLimit(opts, op, type, shape) {
    var n = BYTES[type] || 1;
    for (var i = 0; i < shape.length; i++) n *= shape[i];
    if (n > MAX_BYTES) throw bad(opts, op, 'the output tensor is too large.');
    for (var j = 0; j < shape.length; j++) if (!(shape[j] > 0) || shape[j] > 4294967295 || shape[j] !== Math.floor(shape[j])) throw bad(opts, op, 'an output dimension is not a positive integer.');
}
/* (a new operation node: its outputs' operands) */
function node(b, opts, op, inputs, outs, fn, extra) {
    var bst = bs(b);
    outs.forEach(function (o) { outLimit(opts, op, o.type, o.shape); });
    var nd = { op: op, inputs: inputs, fn: fn, label: labelOf(opts), outs: [] };
    if (extra) Object.keys(extra).forEach(function (k) { nd[k] = extra[k]; });
    var operands = outs.map(function (o, i) {
        var st = { b: b, type: o.type, shape: o.shape.slice(), kind: 'op', node: nd, index: i };
        nd.outs.push(st);
        return newOperand(st);
    });
    return operands;
}
function opts0(v, op) {
    if (v === undefined || v === null) return {};
    if (!isObj(v)) throw TE("Failed to execute '" + op + "' on 'MLGraphBuilder': options is not an object.");
    return v;
}

/* ================================================================ shapes */
function strides(sh) { var s = new Array(sh.length), m = 1; for (var i = sh.length - 1; i >= 0; i--) { s[i] = m; m *= sh[i]; } return s; }
function sameShape(a, b) { if (a.length !== b.length) return false; for (var i = 0; i < a.length; i++) if (a[i] !== b[i]) return false; return true; }
/* (bidirectional broadcast: the result shape, or null) */
function bcast2(a, b) {
    var r = Math.max(a.length, b.length), out = new Array(r);
    for (var i = 0; i < r; i++) {
        var x = i - (r - a.length) >= 0 ? a[i - (r - a.length)] : 1;
        var y = i - (r - b.length) >= 0 ? b[i - (r - b.length)] : 1;
        if (x !== y && x !== 1 && y !== 1) return null;
        out[i] = x === 1 ? y : x;
    }
    return out;
}
/* (unidirectional: `from` broadcast to `to`) */
function unibcast(from, to) {
    if (from.length > to.length) return false;
    for (var i = 0; i < from.length; i++) {
        var x = from[from.length - 1 - i], y = to[to.length - 1 - i];
        if (x !== y && x !== 1) return false;
    }
    return true;
}
/* (each output element's index in a right-aligned broadcast input) */
function bmap(out, inn) {
    var n = sizeOf(out), r = out.length, off = r - inn.length, is = strides(inn), map = new Int32Array(n);
    if (sameShape(out, inn)) { for (var q = 0; q < n; q++) map[q] = q; return map; }
    var coord = new Array(r).fill(0);
    for (var i = 0; i < n; i++) {
        var k = 0;
        for (var d = off; d < r; d++) if (inn[d - off] !== 1) k += coord[d] * is[d - off];
        map[i] = k;
        for (var d2 = r - 1; d2 >= 0; d2--) { if (++coord[d2] < out[d2]) break; coord[d2] = 0; }
    }
    return map;
}
function expandTo(v, from, to) {
    var m = bmap(to, from), out = new Float64Array(m.length);
    for (var i = 0; i < m.length; i++) out[i] = v[m[i]];
    return out;
}
/* (values in the order of a permuted shape: out shape[i] = shape[perm[i]]) */
function permute(v, shape, perm) {
    var r = shape.length, os = perm.map(function (p) { return shape[p]; }), is = strides(shape), n = v.length;
    var out = new Float64Array(n), coord = new Array(r).fill(0);
    var pst = perm.map(function (p) { return is[p]; });
    for (var i = 0; i < n; i++) {
        var k = 0;
        for (var d = 0; d < r; d++) k += coord[d] * pst[d];
        out[i] = v[k];
        for (var d2 = r - 1; d2 >= 0; d2--) { if (++coord[d2] < os[d2]) break; coord[d2] = 0; }
    }
    return out;
}
function ulongOk(x) { return x >= 0 && x <= 4294967295 && x === Math.floor(x); }

/* ================================================================ option readers */
function num(v, dflt, what) {
    if (v === undefined) return dflt;
    if (typeof v === 'bigint') return Number(v);
    var x = Number(v);
    if (typeof v === 'symbol') throw TE(what + ' is not a number.');
    return x;
}
function bool(v, d) { return v === undefined ? d : !!v; }
function seqOpt(v, what) { return v === undefined ? undefined : ulongSeq(v, what); }
function axisArg(v, what) {
    if (v === undefined) throw TE(what + ' is required.');
    return ulong(v, what);
}
function axesOpt(o, op, rank, dflt) {
    if (o.axes === undefined) return dflt;
    var axes = ulongSeq(o.axes, 'axes');
    var seen = {};
    axes.forEach(function (a) {
        if (a >= rank) throw bad(o, op, 'an axis ' + a + ' is out of range.');
        if (seen[a]) throw bad(o, op, 'the axes have a duplicate ' + a + '.');
        seen[a] = 1;
    });
    return axes;
}
function optOperand(b, o, op, key) {
    if (o[key] === undefined) return null;
    return opState(b, o[key], o, op, key);
}
var ACTS = ['relu', 'sigmoid', 'tanh'];
function actFn(n) {
    if (n === 'relu') return function (x) { return x > 0 ? x : 0; };
    if (n === 'sigmoid') return function (x) { return 1 / (1 + Math.exp(-x)); };
    return Math.tanh;
}

/* ================================================================ math */
function erf(x) {
    var a = Math.abs(x), s = x < 0 ? -1 : 1;
    if (a < 2.5) {
        var sum = 0, term = a, n = 0, x2 = a * a;
        /* (erf = 2/sqrt(pi) * sum (-1)^n x^(2n+1) / (n! (2n+1))) */
        for (n = 0; n < 80; n++) {
            var t = term / (2 * n + 1);
            sum += t;
            if (Math.abs(t) < 1e-17 * Math.abs(sum)) break;
            term *= -x2 / (n + 1);
        }
        return s * sum * 1.1283791670955126;
    }
    if (a > 6) return s;
    /* (erfc by its continued fraction) */
    var f = 0;
    for (var k = 60; k >= 1; k--) f = (k / 2) / (a + f);
    var erfc = Math.exp(-a * a) / Math.sqrt(Math.PI) / (a + f);
    return s * (1 - erfc);
}
function roundEven(x) {
    if (!isFinite(x)) return x;
    var r = Math.round(x);
    if (Math.abs(x - Math.trunc(x)) === 0.5) r = 2 * Math.round(x / 2);
    return r;
}
function map1(v, f) { var o = new Float64Array(v.length); for (var i = 0; i < v.length; i++) o[i] = f(v[i]); return o; }

/* ================================================================ builder methods */
var P = MLGraphBuilder.prototype;
function def(name, f) { var o = {}; o[name] = f; methods(P, o); }

var VIEW_OK = { float32: ['Float32Array'], float16: ['Float16Array', 'Uint16Array'], int32: ['Int32Array'], uint32: ['Uint32Array'],
                int64: ['BigInt64Array'], uint64: ['BigUint64Array'], int8: ['Int8Array'], uint8: ['Uint8Array'] };
def('input', function (name, desc) {
    live(this, 'input');
    if (arguments.length < 2) throw TE("Failed to execute 'input' on 'MLGraphBuilder': 2 arguments required.");
    name = String(name);
    var what = "Failed to execute 'input' on 'MLGraphBuilder'";
    if (!name) throw TE(what + ': The name is empty.');
    var d = readDescriptor(desc, what);
    checkDescriptor(d, what);
    return newOperand({ b: this, type: d.type, shape: d.shape, kind: 'input', name: name });
});
def('constant', function (a, b) {
    live(this, 'constant');
    var what = "Failed to execute 'constant' on 'MLGraphBuilder'";
    if (isObj(a) && TS.get(a)) {
        var t = TS.get(a);
        if (!t.constant) throw TE(what + ': The tensor is not a constant tensor.');
        if (t.ctx !== bs(this).ctx) throw TE(what + ": The tensor is another context's.");
        if (t.destroyed) throw TE(what + ': The tensor is destroyed.');
        return newOperand({ b: this, type: t.type, shape: t.shape.slice(), kind: 'constant', value: readNumbers(t.type, t.bytes, sizeOf(t.shape)) });
    }
    if (!isObj(a)) {
        var type = String(a);
        if (GLOBAL_TYPES.indexOf(type) < 0) throw TE(what + ": The provided value '" + type + "' is not a supported MLOperandDataType.");
        if (typeof b === 'bigint' && type !== 'int64' && type !== 'uint64') throw TE(what + ': A BigInt value is only for int64 and uint64.');
        var v = typeof b === 'bigint' ? Number(b) : Number(b);
        var arr = new Float64Array(1);
        arr[0] = FT[type] ? v : (type === 'int64' || type === 'uint64' ? Math.trunc(v) : toInt(type, v));
        if (FT[type]) arr[0] = roundTo(type, v);
        return newOperand({ b: this, type: type, shape: [], kind: 'constant', value: arr });
    }
    var d = readDescriptor(a, what);
    checkDescriptor(d, what);
    var src = viewBytes(b);
    if (!src) throw TE(what + ': The buffer is not an AllowSharedBufferSource.');
    if (ArrayBuffer.isView(b) && !(b instanceof DataView)) {
        var nm = b[Symbol.toStringTag];
        if (nm !== 'Uint8Array' && VIEW_OK[d.type].indexOf(nm) < 0) throw TE(what + ': The buffer view type ' + nm + " doesn't match the data type " + d.type + '.');
    }
    if (src.byteLength !== sizeOf(d.shape) * BYTES[d.type]) throw TE(what + ": The buffer's byte length doesn't match the descriptor.");
    return newOperand({ b: this, type: d.type, shape: d.shape, kind: 'constant', value: readNumbers(d.type, src.slice(), sizeOf(d.shape)) });
});
def('build', function (outputs) {
    var s;
    try { s = bs(this); } catch (e) { return Promise.reject(e); }
    var what = "Failed to execute 'build' on 'MLGraphBuilder': ";
    if (s.built) return Promise.reject(DE('InvalidStateError', what + 'The graph has been built.'));
    if (CX.get(s.ctx).destroyed) return Promise.reject(DE('InvalidStateError', what + 'The context is destroyed.'));
    try {
        if (!isObj(outputs)) throw TE(what + 'outputs is not a record.');
        var names = Object.keys(outputs);
        if (!names.length) throw TE(what + 'At least one output needs to be provided.');
        var self = this, outs = {}, ins = {}, seenOps = new Set();
        names.forEach(function (n) {
            if (!n) throw TE(what + 'The output name is empty.');
            var st = isObj(outputs[n]) ? OPS.get(outputs[n]) : null;
            if (!st) throw TE(what + "'" + n + "' is not an MLOperand.");
            if (st.b !== self) throw TE(what + "'" + n + "' is from another builder.");
            if (st.kind !== 'op') throw TE(what + "'" + n + "' is an input or a constant operand.");
            outs[n] = { type: st.type, shape: st.shape.slice(), state: st };
        });
        var stack = names.map(function (n) { return outs[n].state; });
        while (stack.length) {
            var st = stack.pop();
            if (seenOps.has(st)) continue;
            seenOps.add(st);
            if (st.kind === 'input') {
                if (ins[st.name] && ins[st.name].state !== st) throw TE(what + "The input name '" + st.name + "' is duplicated.");
                ins[st.name] = { type: st.type, shape: st.shape.slice(), state: st };
            } else if (st.kind === 'op') {
                st.node.inputs.forEach(function (x) { if (x) stack.push(x); });
            }
        }
        s.built = true;
        var g = Object.create(MLGraph.prototype);
        GS.set(g, { ctx: s.ctx, inputs: ins, outputs: outs, destroyed: false });
        return Promise.resolve(g);
    } catch (e) { return Promise.reject(e); }
});

/* ---- element-wise binary ---- */
var BIN = {
    add: function (a, b) { return a + b; }, sub: function (a, b) { return a - b; }, mul: function (a, b) { return a * b; },
    div: function (a, b) { return a / b; }, max: function (a, b) { return a !== a || b !== b ? NaN : Math.max(a, b); },
    min: function (a, b) { return a !== a || b !== b ? NaN : Math.min(a, b); }, pow: Math.pow,
    equal: function (a, b) { return a === b ? 1 : 0; }, notEqual: function (a, b) { return a !== b ? 1 : 0; },
    greater: function (a, b) { return a > b ? 1 : 0; }, greaterOrEqual: function (a, b) { return a >= b ? 1 : 0; },
    lesser: function (a, b) { return a < b ? 1 : 0; }, lesserOrEqual: function (a, b) { return a <= b ? 1 : 0; },
    logicalAnd: function (a, b) { return a && b ? 1 : 0; }, logicalOr: function (a, b) { return a || b ? 1 : 0; },
    logicalXor: function (a, b) { return !a !== !b ? 1 : 0; }
};
var INTDIV = { int32: 1, uint32: 1, int64: 1, uint64: 1, int8: 1, uint8: 1 };
Object.keys(BIN).forEach(function (name) {
    var f = BIN[name], cmp = !/^(add|sub|mul|div|max|min|pow)$/.test(name);
    def(name, function (a, b, options) {
        live(this, name);
        var o = opts0(options, name);
        var A = opState(this, a, o, name, 'a'), B = opState(this, b, o, name, 'b');
        if (A.type !== B.type) throw bad(o, name, 'The input data types don\'t match.');
        limit(o, name, 'a', A); limit(o, name, 'b', B);
        var sh = bcast2(A.shape, B.shape);
        if (!sh) throw bad(o, name, "The input shapes aren't broadcastable.");
        var ff = f;
        if (name === 'div' && INTDIV[A.type]) ff = function (x, y) { return y === 0 ? 0 : Math.trunc(x / y); };
        if (name === 'pow' && INTDIV[A.type]) ff = function (x, y) { return Math.trunc(Math.pow(x, y)); };
        return node(this, o, name, [A, B], [{ type: cmp ? 'uint8' : A.type, shape: sh }], function (v) {
            var ma = bmap(sh, A.shape), mb = bmap(sh, B.shape), out = new Float64Array(ma.length);
            for (var i = 0; i < out.length; i++) out[i] = ff(v[0][ma[i]], v[1][mb[i]]);
            return [out];
        })[0];
    });
});

/* ---- element-wise unary ---- */
var UN = {
    abs: Math.abs, ceil: Math.ceil, cos: Math.cos, erf: erf, exp: Math.exp, floor: Math.floor, identity: function (x) { return x; },
    log: Math.log, neg: function (x) { return -x; }, reciprocal: function (x) { return 1 / x; }, sin: Math.sin, sqrt: Math.sqrt,
    tan: Math.tan, sign: function (x) { return x > 0 ? 1 : x < 0 ? -1 : x; }, roundEven: roundEven,
    relu: function (x) { return x > 0 ? x : x !== x ? x : 0; }, sigmoid: function (x) { return 1 / (1 + Math.exp(-x)); },
    tanh: Math.tanh, softsign: function (x) { return x / (1 + Math.abs(x)); },
    softplus: function (x) { return x > 30 ? x : Math.log1p(Math.exp(x)); },
    gelu: function (x) { return 0.5 * x * (1 + erf(x / Math.SQRT2)); },
    hardSwish: function (x) { return x * Math.max(0, Math.min(6, x + 3)) / 6; },
    logicalNot: function (x) { return x ? 0 : 1; }, isNaN: function (x) { return x !== x ? 1 : 0; },
    isInfinite: function (x) { return x === Infinity || x === -Infinity ? 1 : 0; }
};
Object.keys(UN).forEach(function (name) {
    var f = UN[name], key = /^(logicalNot|isNaN|isInfinite)$/.test(name) ? 'a' : 'input';
    var outU8 = key === 'a';
    def(name, function (x, options) {
        live(this, name);
        var o = opts0(options, name);
        var X = opState(this, x, o, name, key);
        limit(o, name, key, X);
        return node(this, o, name, [X], [{ type: outU8 ? 'uint8' : X.type, shape: X.shape }], function (v) { return [map1(v[0], f)]; })[0];
    });
});
/* (unary operators with options) */
function unaryOpt(name, mk) {
    def(name, function (x, options) {
        live(this, name);
        var o = opts0(options, name);
        var X = opState(this, x, o, name, 'input');
        limit(o, name, 'input', X);
        var f = mk(o, X);
        return node(this, o, name, [X], [{ type: X.type, shape: X.shape }], function (v) { return [map1(v[0], f)]; })[0];
    });
}
unaryOpt('elu', function (o) { var a = floatOpt(o.alpha, 1, 'alpha'); return function (x) { return x >= 0 ? x : a * (Math.exp(x) - 1); }; });
unaryOpt('leakyRelu', function (o) { var a = floatOpt(o.alpha, 0.01, 'alpha'); return function (x) { return x >= 0 ? x : a * x; }; });
unaryOpt('linear', function (o) { var a = floatOpt(o.alpha, 1, 'alpha'), b = floatOpt(o.beta, 0, 'beta'); return function (x) { return a * x + b; }; });
unaryOpt('hardSigmoid', function (o) { var a = floatOpt(o.alpha, 0.2, 'alpha'), b = floatOpt(o.beta, 0.5, 'beta'); return function (x) { return Math.max(0, Math.min(1, a * x + b)); }; });
unaryOpt('clamp', function (o, X) {
    if ((typeof o.minValue === 'bigint' || typeof o.maxValue === 'bigint') && X.type !== 'int64' && X.type !== 'uint64') throw TE("Failed to execute 'clamp' on 'MLGraphBuilder': A BigInt is only for int64 and uint64 operands.");
    var lo = num(o.minValue, -Infinity, 'minValue'), hi = num(o.maxValue, Infinity, 'maxValue');
    if (lo !== lo) lo = -Infinity;
    if (hi !== hi) hi = Infinity;
    if (lo > hi) throw bad(o, 'clamp', 'minValue is greater than maxValue.');
    return function (x) { return x !== x ? x : Math.min(hi, Math.max(lo, x)); };
});

def('cast', function (x, type, options) {
    live(this, 'cast');
    var o = opts0(options, 'cast');
    var X = opState(this, x, o, 'cast', 'input');
    type = String(type);
    if (ALL_TYPES.indexOf(type) < 0) throw TE("Failed to execute 'cast' on 'MLGraphBuilder': The provided value '" + type + "' is not a valid enum value of type MLOperandDataType.");
    limit(o, 'cast', 'input', X);
    limit(o, 'cast', 'output', { type: type, shape: X.shape });
    return node(this, o, 'cast', [X], [{ type: type, shape: X.shape }], function (v) {
        return [FT[type] ? v[0].slice() : map1(v[0], function (n) { return toInt(type, n); })];
    })[0];
});

/* ---- argMin / argMax ---- */
['argMin', 'argMax'].forEach(function (name) {
    def(name, function (x, axis, options) {
        live(this, name);
        var o = opts0(options, name);
        var X = opState(this, x, o, name, 'input');
        axis = axisArg(axis, 'axis');
        limit(o, name, 'input', X);
        if (axis >= X.shape.length) throw bad(o, name, 'The axis is out of range.');
        var keep = bool(o.keepDimensions, false);
        var ot = enumOpt(o.outputDataType, ['int32', 'int64', 'uint32', 'uint64'], 'int32', 'MLOperandDataType');
        limit(o, name, 'output', { type: ot, shape: [] });
        var sh = X.shape.slice();
        if (keep) sh[axis] = 1; else sh.splice(axis, 1);
        var isMax = name === 'argMax';
        return node(this, o, name, [X], [{ type: ot, shape: sh }], function (v) {
            var outer = sizeOf(X.shape.slice(0, axis)), len = X.shape[axis], inner = sizeOf(X.shape.slice(axis + 1));
            var out = new Float64Array(outer * inner);
            for (var p = 0; p < outer; p++) for (var q = 0; q < inner; q++) {
                var best = 0, bv = v[0][p * len * inner + q];
                for (var k = 1; k < len; k++) {
                    var e = v[0][(p * len + k) * inner + q];
                    if (isMax ? e > bv : e < bv) { bv = e; best = k; }
                }
                out[p * inner + q] = best;
            }
            return [out];
        })[0];
    });
});

/* ---- normalizations ---- */
def('batchNormalization', function (x, mean, variance, options) {
    var op = 'batchNormalization';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input'), M = opState(this, mean, o, op, 'mean'), V = opState(this, variance, o, op, 'variance');
    var S = optOperand(this, o, op, 'scale'), B = optOperand(this, o, op, 'bias');
    var axis = o.axis === undefined ? 1 : ulong(o.axis, 'axis');
    var eps = floatOpt(o.epsilon, 1e-5, 'epsilon');
    limit(o, op, 'input', X);
    if (axis >= X.shape.length) throw bad(o, op, 'The axis is out of range.');
    var c = X.shape[axis];
    [[M, 'mean'], [V, 'variance'], [S, 'scale'], [B, 'bias']].forEach(function (p) {
        if (!p[0]) return;
        if (p[0].type !== X.type) throw bad(o, op, 'The ' + p[1] + " data type doesn't match the input's.");
        limit(o, op, p[1], p[0]);
        if (p[0].shape.length !== 1 || p[0].shape[0] !== c) throw bad(o, op, 'The ' + p[1] + ' shape is not [' + c + '].');
    });
    return node(this, o, op, [X, M, V, S, B], [{ type: X.type, shape: X.shape }], function (v) {
        var inner = sizeOf(X.shape.slice(axis + 1)), out = new Float64Array(v[0].length);
        for (var i = 0; i < out.length; i++) {
            var ch = Math.floor(i / inner) % c;
            var y = (v[0][i] - v[1][ch]) / Math.sqrt(v[2][ch] + eps);
            if (v[3]) y *= v[3][ch];
            if (v[4]) y += v[4][ch];
            out[i] = y;
        }
        return [out];
    })[0];
});
def('instanceNormalization', function (x, options) {
    var op = 'instanceNormalization';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input');
    var S = optOperand(this, o, op, 'scale'), B = optOperand(this, o, op, 'bias');
    var eps = floatOpt(o.epsilon, 1e-5, 'epsilon');
    var layout = enumOpt(o.layout, ['nchw', 'nhwc'], 'nchw', 'MLInputOperandLayout');
    limit(o, op, 'input', X);
    var c = layout === 'nchw' ? X.shape[1] : X.shape[3];
    [[S, 'scale'], [B, 'bias']].forEach(function (p) {
        if (!p[0]) return;
        if (p[0].type !== X.type) throw bad(o, op, 'The ' + p[1] + " data type doesn't match the input's.");
        limit(o, op, p[1], p[0]);
        if (p[0].shape.length !== 1 || p[0].shape[0] !== c) throw bad(o, op, 'The ' + p[1] + ' shape is not [' + c + '].');
    });
    return node(this, o, op, [X, S, B], [{ type: X.type, shape: X.shape }], function (v) {
        var sh = X.shape, x0 = layout === 'nhwc' ? permute(v[0], sh, [0, 3, 1, 2]) : v[0];
        var N = sh[0], C = c, HW = x0.length / (N * C), out = new Float64Array(x0.length);
        for (var n = 0; n < N; n++) for (var ch = 0; ch < C; ch++) {
            var base = (n * C + ch) * HW, m = 0, s2 = 0, k;
            for (k = 0; k < HW; k++) m += x0[base + k];
            m /= HW;
            for (k = 0; k < HW; k++) { var d = x0[base + k] - m; s2 += d * d; }
            s2 /= HW;
            var den = Math.sqrt(s2 + eps);
            for (k = 0; k < HW; k++) {
                var y = (x0[base + k] - m) / den;
                if (v[1]) y *= v[1][ch];
                if (v[2]) y += v[2][ch];
                out[base + k] = y;
            }
        }
        if (layout === 'nhwc') out = permute(out, [sh[0], sh[3], sh[1], sh[2]], [0, 2, 3, 1]);
        return [out];
    })[0];
});
def('layerNormalization', function (x, options) {
    var op = 'layerNormalization';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input');
    var S = optOperand(this, o, op, 'scale'), B = optOperand(this, o, op, 'bias');
    var eps = floatOpt(o.epsilon, 1e-5, 'epsilon');
    limit(o, op, 'input', X);
    var r = X.shape.length, dflt = [];
    for (var i = 1; i < r; i++) dflt.push(i);
    var axes = axesOpt(o, op, r, dflt);
    var want = axes.map(function (a) { return X.shape[a]; });
    [[S, 'scale'], [B, 'bias']].forEach(function (p) {
        if (!p[0]) return;
        if (p[0].type !== X.type) throw bad(o, op, 'The ' + p[1] + " data type doesn't match the input's.");
        limit(o, op, p[1], p[0]);
        if (!sameShape(p[0].shape, want)) throw bad(o, op, 'The ' + p[1] + " shape doesn't match the axes.");
    });
    return node(this, o, op, [X, S, B], [{ type: X.type, shape: X.shape }], function (v) {
        var sh = X.shape, n = v[0].length, st = strides(sh), out = new Float64Array(n);
        var isAx = sh.map(function (_, d) { return axes.indexOf(d) >= 0; });
        var groups = new Map(), key = new Int32Array(n), sidx = new Int32Array(n);
        var wst = strides(want);
        for (var i = 0; i < n; i++) {
            var g = 0, si = 0, rem = i;
            for (var d = 0; d < sh.length; d++) {
                var cd = Math.floor(rem / st[d]); rem -= cd * st[d];
                if (!isAx[d]) g = g * sh[d] + cd;
            }
            for (var a = 0; a < axes.length; a++) si += Math.floor(i / st[axes[a]]) % sh[axes[a]] * wst[a];
            key[i] = g; sidx[i] = si;
        }
        var cnt = sizeOf(want), sums = {}, sq = {};
        for (i = 0; i < n; i++) sums[key[i]] = (sums[key[i]] || 0) + v[0][i];
        for (i = 0; i < n; i++) { var dd = v[0][i] - sums[key[i]] / cnt; sq[key[i]] = (sq[key[i]] || 0) + dd * dd; }
        for (i = 0; i < n; i++) {
            var mean = sums[key[i]] / cnt, y = (v[0][i] - mean) / Math.sqrt(sq[key[i]] / cnt + eps);
            if (v[1]) y *= v[1][sidx[i]];
            if (v[2]) y += v[2][sidx[i]];
            out[i] = y;
        }
        return [out];
    })[0];
});

/* ---- concat ---- */
def('concat', function (inputs, axis, options) {
    var op = 'concat';
    live(this, op);
    var o = opts0(options, op);
    if (!isObj(inputs) || typeof inputs[Symbol.iterator] !== 'function') throw TE("Failed to execute 'concat' on 'MLGraphBuilder': inputs is not a sequence.");
    var self = this;
    var L = Array.from(inputs).map(function (x) { return opState(self, x, o, op, 'inputs'); });
    axis = axisArg(axis, 'axis');
    if (!L.length) throw bad(o, op, 'The inputs are empty.');
    var t = L[0].type, r = L[0].shape.length;
    L.forEach(function (s) {
        limit(o, op, 'inputs', s);
        if (s.type !== t) throw bad(o, op, "The inputs' data types don't match.");
        if (s.shape.length !== r) throw bad(o, op, "The inputs' ranks don't match.");
    });
    if (axis >= r) throw bad(o, op, 'The axis is out of range.');
    var sh = L[0].shape.slice(), sum = 0;
    L.forEach(function (s) {
        for (var d = 0; d < r; d++) if (d !== axis && s.shape[d] !== sh[d]) throw bad(o, op, "The inputs' shapes don't match.");
        sum += s.shape[axis];
    });
    if (sum > 4294967295) throw bad(o, op, 'The concatenated dimension is too large.');
    sh[axis] = sum;
    return node(this, o, op, L, [{ type: t, shape: sh }], function (v) {
        var outer = sizeOf(sh.slice(0, axis)), inner = sizeOf(sh.slice(axis + 1)), out = new Float64Array(sizeOf(sh)), off = 0;
        L.forEach(function (s, j) {
            var len = s.shape[axis];
            for (var p = 0; p < outer; p++) for (var k = 0; k < len * inner; k++) out[(p * sum + off) * inner + k] = v[j][p * len * inner + k];
            off += len;
        });
        return [out];
    })[0];
});

/* ---- conv2d, convTranspose2d ---- */
function len2(v, n, what, o, op, dflt) {
    if (v === undefined) return dflt;
    var a = ulongSeq(v, what);
    if (a.length !== n) throw bad(o, op, 'The length of ' + what + ' is not ' + n + '.');
    return a;
}
var TO_OIHW = { oihw: [0, 1, 2, 3], hwio: [3, 2, 0, 1], ohwi: [0, 3, 1, 2], ihwo: [3, 0, 1, 2] };
var TO_IOHW = { iohw: [0, 1, 2, 3], hwoi: [3, 2, 0, 1], ohwi: [3, 0, 1, 2] };
def('conv2d', function (x, filter, options) {
    var op = 'conv2d';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input'), F = opState(this, filter, o, op, 'filter'), B = optOperand(this, o, op, 'bias');
    var il = enumOpt(o.inputLayout, ['nchw', 'nhwc'], 'nchw', 'MLInputOperandLayout');
    var fl = enumOpt(o.filterLayout, ['oihw', 'hwio', 'ohwi', 'ihwo'], 'oihw', 'MLConv2dFilterOperandLayout');
    var pad = len2(o.padding, 4, 'padding', o, op, [0, 0, 0, 0]);
    var st = len2(o.strides, 2, 'strides', o, op, [1, 1]);
    var dl = len2(o.dilations, 2, 'dilations', o, op, [1, 1]);
    var groups = o.groups === undefined ? 1 : ulong(o.groups, 'groups');
    limit(o, op, 'input', X); limit(o, op, 'filter', F);
    if (F.type !== X.type) throw bad(o, op, "The filter data type doesn't match the input's.");
    if (st[0] < 1 || st[1] < 1) throw bad(o, op, 'A stride is less than 1.');
    if (dl[0] < 1 || dl[1] < 1) throw bad(o, op, 'A dilation is less than 1.');
    if (groups < 1) throw bad(o, op, 'groups is less than 1.');
    var xs = X.shape, N = xs[0], C = il === 'nchw' ? xs[1] : xs[3], H = il === 'nchw' ? xs[2] : xs[1], W = il === 'nchw' ? xs[3] : xs[2];
    var fp = TO_OIHW[fl], fs = fp.map(function (p) { return F.shape[p]; });
    var OC = fs[0], IC = fs[1], KH = fs[2], KW = fs[3];
    if (C % groups) throw bad(o, op, 'The input channels are not divisible by groups.');
    if (C / groups !== IC) throw bad(o, op, "The input channels / groups don't match the filter input channels.");
    if (OC % groups) throw bad(o, op, 'The output channels are not divisible by groups.');
    if (N * C * (H + pad[0] + pad[1]) * (W + pad[2] + pad[3]) * BYTES[X.type] > MAX_BYTES) throw bad(o, op, 'The padded input is too large.');
    var oh = convOut(o, op, H, KH, st[0], dl[0], pad[0], pad[1], 'height'), ow = convOut(o, op, W, KW, st[1], dl[1], pad[2], pad[3], 'width');
    if (B) {
        limit(o, op, 'bias', B);
        if (B.type !== X.type) throw bad(o, op, "The bias data type doesn't match the input's.");
        if (B.shape.length !== 1 || B.shape[0] !== OC) throw bad(o, op, 'The bias shape is not [output_channels].');
    }
    var osh = il === 'nchw' ? [N, OC, oh, ow] : [N, oh, ow, OC];
    return node(this, o, op, [X, F, B], [{ type: X.type, shape: osh }], function (v) {
        var xin = il === 'nhwc' ? permute(v[0], xs, [0, 3, 1, 2]) : v[0];
        var w = permute(v[1], F.shape, fp), out = new Float64Array(N * OC * oh * ow);
        var ocg = OC / groups;
        for (var n = 0; n < N; n++) for (var oc = 0; oc < OC; oc++) {
            var g = Math.floor(oc / ocg);
            for (var y = 0; y < oh; y++) for (var xx = 0; xx < ow; xx++) {
                var acc = v[2] ? v[2][oc] : 0;
                for (var ic = 0; ic < IC; ic++) {
                    var cin = g * IC + ic;
                    for (var kh = 0; kh < KH; kh++) {
                        var iy = y * st[0] + kh * dl[0] - pad[0];
                        if (iy < 0 || iy >= H) continue;
                        for (var kw = 0; kw < KW; kw++) {
                            var ix = xx * st[1] + kw * dl[1] - pad[2];
                            if (ix < 0 || ix >= W) continue;
                            acc += xin[((n * C + cin) * H + iy) * W + ix] * w[((oc * IC + ic) * KH + kh) * KW + kw];
                        }
                    }
                }
                out[((n * OC + oc) * oh + y) * ow + xx] = acc;
            }
        }
        if (il === 'nhwc') out = permute(out, [N, OC, oh, ow], [0, 2, 3, 1]);
        return [out];
    })[0];
});
function convOut(o, op, size, k, s, d, pb, pe, what) {
    var eff = (k - 1) * d + 1;
    if (!ulongOk(eff) || !ulongOk((k - 1) * d)) throw bad(o, op, 'The effective filter ' + what + ' is too large.');
    var padded = size + pb + pe;
    if (!ulongOk(padded)) throw bad(o, op, 'The padded input ' + what + ' is too large.');
    if (s > padded) throw bad(o, op, 'A stride is larger than the padded input ' + what + '.');
    if (d > padded) throw bad(o, op, 'A dilation is larger than the padded input ' + what + '.');
    if (eff > padded) throw bad(o, op, 'The effective filter ' + what + ' is larger than the padded input.');
    return Math.floor((padded - eff) / s) + 1;
}
def('convTranspose2d', function (x, filter, options) {
    var op = 'convTranspose2d';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input'), F = opState(this, filter, o, op, 'filter'), B = optOperand(this, o, op, 'bias');
    var il = enumOpt(o.inputLayout, ['nchw', 'nhwc'], 'nchw', 'MLInputOperandLayout');
    var fl = enumOpt(o.filterLayout, ['iohw', 'hwoi', 'ohwi'], 'iohw', 'MLConvTranspose2dFilterOperandLayout');
    var pad = len2(o.padding, 4, 'padding', o, op, [0, 0, 0, 0]);
    var st = len2(o.strides, 2, 'strides', o, op, [1, 1]);
    var dl = len2(o.dilations, 2, 'dilations', o, op, [1, 1]);
    var opad = len2(o.outputPadding, 2, 'outputPadding', o, op, [0, 0]);
    var osz = len2(o.outputSizes, 2, 'outputSizes', o, op, null);
    var groups = o.groups === undefined ? 1 : ulong(o.groups, 'groups');
    limit(o, op, 'input', X); limit(o, op, 'filter', F);
    if (F.type !== X.type) throw bad(o, op, "The filter data type doesn't match the input's.");
    if (st[0] < 1 || st[1] < 1) throw bad(o, op, 'A stride is less than 1.');
    if (dl[0] < 1 || dl[1] < 1) throw bad(o, op, 'A dilation is less than 1.');
    if (groups < 1) throw bad(o, op, 'groups is less than 1.');
    var xs = X.shape, N = xs[0], C = il === 'nchw' ? xs[1] : xs[3], H = il === 'nchw' ? xs[2] : xs[1], W = il === 'nchw' ? xs[3] : xs[2];
    var fp = TO_IOHW[fl], fs = fp.map(function (p) { return F.shape[p]; });
    var IC = fs[0], OCG = fs[1], KH = fs[2], KW = fs[3];
    if (C !== IC) throw bad(o, op, "The input channels don't match the filter input channels.");
    var OC = OCG * groups;
    if (!ulongOk(OC)) throw bad(o, op, 'The output channels are too large.');
    var oh, ow;
    var calc = function (size, k, s, d, pb, pe, what) {
        var eff = (k - 1) * d + 1;
        if (!ulongOk(eff) || !ulongOk((k - 1) * d)) throw bad(o, op, 'The effective filter ' + what + ' is too large.');
        var r = (size - 1) * s + eff - pb - pe;
        if (!(r > 0)) throw bad(o, op, 'The padding ' + what + ' is too large.');
        return r;
    };
    var ch = calc(H, KH, st[0], dl[0], pad[0], pad[1], 'height'), cw = calc(W, KW, st[1], dl[1], pad[2], pad[3], 'width');
    if (osz) {
        if (osz[0] < 1 || osz[1] < 1) throw bad(o, op, 'outputSizes are not greater than 0.');
        if (osz[0] < ch || osz[0] >= ch + st[0] || osz[1] < cw || osz[1] >= cw + st[1]) throw bad(o, op, "The outputSizes don't match the computed output size.");
        oh = osz[0]; ow = osz[1];
    } else {
        if (opad[0] >= st[0] || opad[1] >= st[1]) throw bad(o, op, 'The outputPadding is not smaller than the stride.');
        oh = ch + opad[0]; ow = cw + opad[1];
    }
    if (st[0] > oh || st[1] > ow) throw bad(o, op, 'A stride is larger than the output size.');
    if (dl[0] > oh || dl[1] > ow) throw bad(o, op, 'A dilation is larger than the output size.');
    if (B) {
        limit(o, op, 'bias', B);
        if (B.type !== X.type) throw bad(o, op, "The bias data type doesn't match the input's.");
        if (B.shape.length !== 1 || B.shape[0] !== OC) throw bad(o, op, 'The bias shape is not [output_channels].');
    }
    var osh = il === 'nchw' ? [N, OC, oh, ow] : [N, oh, ow, OC];
    return node(this, o, op, [X, F, B], [{ type: X.type, shape: osh }], function (v) {
        var xin = il === 'nhwc' ? permute(v[0], xs, [0, 3, 1, 2]) : v[0];
        var w = permute(v[1], F.shape, fp), out = new Float64Array(N * OC * oh * ow);
        var icg = C / groups;
        for (var n = 0; n < N; n++) for (var ic = 0; ic < C; ic++) {
            var g = Math.floor(ic / icg);
            for (var iy = 0; iy < H; iy++) for (var ix = 0; ix < W; ix++) {
                var xv = xin[((n * C + ic) * H + iy) * W + ix];
                for (var oc = 0; oc < OCG; oc++) {
                    var occ = g * OCG + oc;
                    for (var kh = 0; kh < KH; kh++) {
                        var y = iy * st[0] + kh * dl[0] - pad[0];
                        if (y < 0 || y >= oh) continue;
                        for (var kw = 0; kw < KW; kw++) {
                            var xx = ix * st[1] + kw * dl[1] - pad[2];
                            if (xx < 0 || xx >= ow) continue;
                            out[((n * OC + occ) * oh + y) * ow + xx] += xv * w[((ic * OCG + oc) * KH + kh) * KW + kw];
                        }
                    }
                }
            }
        }
        if (v[2]) for (var i = 0; i < out.length; i++) out[i] += v[2][Math.floor(i / (oh * ow)) % OC];
        if (il === 'nhwc') out = permute(out, [N, OC, oh, ow], [0, 2, 3, 1]);
        return [out];
    })[0];
});

/* ---- cumulativeSum ---- */
def('cumulativeSum', function (x, axis, options) {
    var op = 'cumulativeSum';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input');
    axis = axisArg(axis, 'axis');
    limit(o, op, 'input', X);
    if (axis >= X.shape.length) throw bad(o, op, 'The axis is out of range.');
    var ex = bool(o.exclusive, false), rev = bool(o.reversed, false);
    return node(this, o, op, [X], [{ type: X.type, shape: X.shape }], function (v) {
        var sh = X.shape, outer = sizeOf(sh.slice(0, axis)), len = sh[axis], inner = sizeOf(sh.slice(axis + 1)), out = new Float64Array(v[0].length);
        for (var p = 0; p < outer; p++) for (var q = 0; q < inner; q++) {
            var acc = 0;
            for (var j = 0; j < len; j++) {
                var k = rev ? len - 1 - j : j, idx = (p * len + k) * inner + q;
                if (ex) { out[idx] = acc; acc += v[0][idx]; } else { acc += v[0][idx]; out[idx] = acc; }
            }
        }
        return [out];
    })[0];
});

/* ---- quantization ---- */
function blockIndex(inShape, sShape) {
    var n = sizeOf(inShape), r = inShape.length, map = new Int32Array(n), ss = strides(sShape), coord = new Array(r).fill(0);
    var bsz = inShape.map(function (d, i) { return d / sShape[i]; });
    for (var i = 0; i < n; i++) {
        var k = 0;
        for (var d = 0; d < r; d++) k += Math.floor(coord[d] / bsz[d]) * ss[d];
        map[i] = k;
        for (var d2 = r - 1; d2 >= 0; d2--) { if (++coord[d2] < inShape[d2]) break; coord[d2] = 0; }
    }
    return map;
}
function quantShapes(o, op, X, S, Z) {
    if (S.shape.length !== X.shape.length) throw bad(o, op, "The scale rank doesn't match the input rank.");
    for (var i = 0; i < X.shape.length; i++) if (X.shape[i] % S.shape[i]) throw bad(o, op, 'The scale size is not a factor of the input size.');
    if (!sameShape(Z.shape, S.shape)) throw bad(o, op, "The zeroPoint shape doesn't match the scale shape.");
}
def('dequantizeLinear', function (x, scale, zeroPoint, options) {
    var op = 'dequantizeLinear';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input'), S = opState(this, scale, o, op, 'scale'), Z = opState(this, zeroPoint, o, op, 'zeroPoint');
    limit(o, op, 'input', X); limit(o, op, 'scale', S); limit(o, op, 'zeroPoint', Z);
    if (Z.type !== X.type) throw bad(o, op, "The zeroPoint data type doesn't match the input's.");
    quantShapes(o, op, X, S, Z);
    return node(this, o, op, [X, S, Z], [{ type: S.type, shape: X.shape }], function (v) {
        var m = blockIndex(X.shape, S.shape), out = new Float64Array(v[0].length);
        for (var i = 0; i < out.length; i++) out[i] = (v[0][i] - v[2][m[i]]) * v[1][m[i]];
        return [out];
    })[0];
});
var QRANGE = { int8: [-128, 127], uint8: [0, 255], int32: [-2147483648, 2147483647], uint32: [0, 4294967295] };
def('quantizeLinear', function (x, scale, zeroPoint, options) {
    var op = 'quantizeLinear';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input'), S = opState(this, scale, o, op, 'scale'), Z = opState(this, zeroPoint, o, op, 'zeroPoint');
    limit(o, op, 'input', X); limit(o, op, 'scale', S); limit(o, op, 'zeroPoint', Z);
    if (S.type !== X.type) throw bad(o, op, "The scale data type doesn't match the input's.");
    quantShapes(o, op, X, S, Z);
    var rg = QRANGE[Z.type] || [-Infinity, Infinity];
    return node(this, o, op, [X, S, Z], [{ type: Z.type, shape: X.shape }], function (v) {
        var m = blockIndex(X.shape, S.shape), out = new Float64Array(v[0].length);
        for (var i = 0; i < out.length; i++) out[i] = Math.min(rg[1], Math.max(rg[0], roundEven(v[0][i] / v[1][m[i]]) + v[2][m[i]]));
        return [out];
    })[0];
});

/* ---- expand, reshape, transpose, tile, reverse, slice, pad, split, triangular ---- */
def('expand', function (x, newShape, options) {
    var op = 'expand';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input');
    var ns = ulongSeq(newShape, 'newShape');
    limit(o, op, 'input', X);
    if (ns.length > MAX_RANK) throw bad(o, op, 'The new shape rank is too large.');
    if (ns.some(function (d) { return d === 0; })) throw bad(o, op, 'A new shape dimension is 0.');
    var sh = bcast2(X.shape, ns);
    if (!sh || !sameShape(sh, ns)) throw bad(o, op, "The input isn't broadcastable to the new shape.");
    limit(o, op, 'output', { type: X.type, shape: ns });
    return node(this, o, op, [X], [{ type: X.type, shape: ns }], function (v) { return [expandTo(v[0], X.shape, ns)]; })[0];
});
def('reshape', function (x, newShape, options) {
    var op = 'reshape';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input');
    var ns = ulongSeq(newShape, 'newShape');
    limit(o, op, 'input', X);
    if (ns.some(function (d) { return d === 0; })) throw bad(o, op, 'A new shape dimension is 0.');
    if (sizeOf(ns) !== sizeOf(X.shape)) throw bad(o, op, "The number of elements doesn't match.");
    limit(o, op, 'output', { type: X.type, shape: ns });
    return node(this, o, op, [X], [{ type: X.type, shape: ns }], function (v) { return [v[0].slice()]; })[0];
});
def('transpose', function (x, options) {
    var op = 'transpose';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input');
    var r = X.shape.length, perm;
    if (o.permutation === undefined) { perm = []; for (var i = r - 1; i >= 0; i--) perm.push(i); }
    else perm = ulongSeq(o.permutation, 'permutation');
    limit(o, op, 'input', X);
    if (perm.length !== r) throw bad(o, op, "The permutation length doesn't match the input rank.");
    var seen = {};
    perm.forEach(function (p) {
        if (p >= r) throw bad(o, op, 'A permutation value is out of range.');
        if (seen[p]) throw bad(o, op, 'The permutation has duplicate values.');
        seen[p] = 1;
    });
    var sh = perm.map(function (p) { return X.shape[p]; });
    return node(this, o, op, [X], [{ type: X.type, shape: sh }], function (v) { return [permute(v[0], X.shape, perm)]; })[0];
});
def('tile', function (x, repetitions, options) {
    var op = 'tile';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input');
    var reps = ulongSeq(repetitions, 'repetitions');
    limit(o, op, 'input', X);
    if (reps.length !== X.shape.length) throw bad(o, op, "The repetitions length doesn't match the input rank.");
    if (reps.some(function (d) { return d === 0; })) throw bad(o, op, 'A repetition is 0.');
    var sh = X.shape.map(function (d, i) { return d * reps[i]; });
    if (!sh.every(ulongOk)) throw bad(o, op, 'The output shape is too large.');
    return node(this, o, op, [X], [{ type: X.type, shape: sh }], function (v) {
        var n = sizeOf(sh), out = new Float64Array(n), is = strides(X.shape), os = strides(sh);
        for (var i = 0; i < n; i++) {
            var k = 0;
            for (var d = 0; d < sh.length; d++) k += (Math.floor(i / os[d]) % sh[d] % X.shape[d]) * is[d];
            out[i] = v[0][k];
        }
        return [out];
    })[0];
});
def('reverse', function (x, options) {
    var op = 'reverse';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input');
    limit(o, op, 'input', X);
    var r = X.shape.length, all = [];
    for (var i = 0; i < r; i++) all.push(i);
    var axes = axesOpt(o, op, r, all);
    return node(this, o, op, [X], [{ type: X.type, shape: X.shape }], function (v) {
        var sh = X.shape, n = v[0].length, st = strides(sh), out = new Float64Array(n);
        for (var i = 0; i < n; i++) {
            var k = 0;
            for (var d = 0; d < r; d++) {
                var c = Math.floor(i / st[d]) % sh[d];
                if (axes.indexOf(d) >= 0) c = sh[d] - 1 - c;
                k += c * st[d];
            }
            out[i] = v[0][k];
        }
        return [out];
    })[0];
});
def('slice', function (x, starts, sizes, options) {
    var op = 'slice';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input');
    var s0 = ulongSeq(starts, 'starts'), sz = ulongSeq(sizes, 'sizes');
    var sr = o.strides === undefined ? null : ulongSeq(o.strides, 'strides');
    limit(o, op, 'input', X);
    var r = X.shape.length;
    if (s0.length !== r) throw bad(o, op, "The starts length doesn't match the input rank.");
    if (sz.length !== r) throw bad(o, op, "The sizes length doesn't match the input rank.");
    if (sr && sr.length !== r) throw bad(o, op, "The strides length doesn't match the input rank.");
    var sh = [];
    for (var d = 0; d < r; d++) {
        var stp = sr ? sr[d] : 1;
        if (s0[d] >= X.shape[d]) throw bad(o, op, 'A start index is out of range.');
        if (sz[d] === 0) throw bad(o, op, 'A size is 0.');
        if (s0[d] + sz[d] > X.shape[d]) throw bad(o, op, 'A slice end is out of range.');
        if (stp < 1) throw bad(o, op, 'A stride is less than 1.');
        if (stp > sz[d]) throw bad(o, op, 'A stride is greater than the size to slice.');
        sh.push(Math.ceil(sz[d] / stp));
    }
    return node(this, o, op, [X], [{ type: X.type, shape: sh }], function (v) {
        var n = sizeOf(sh), out = new Float64Array(n), is = strides(X.shape), os = strides(sh);
        for (var i = 0; i < n; i++) {
            var k = 0;
            for (var dd = 0; dd < r; dd++) k += (s0[dd] + (Math.floor(i / os[dd]) % sh[dd]) * (sr ? sr[dd] : 1)) * is[dd];
            out[i] = v[0][k];
        }
        return [out];
    })[0];
});
def('pad', function (x, beginningPadding, endingPadding, options) {
    var op = 'pad';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input');
    var bp = ulongSeq(beginningPadding, 'beginningPadding'), ep = ulongSeq(endingPadding, 'endingPadding');
    var mode = enumOpt(o.mode, ['constant', 'edge', 'reflection'], 'constant', 'MLPaddingMode');
    var val = num(o.value, 0, 'value');
    limit(o, op, 'input', X);
    var r = X.shape.length;
    if (bp.length !== r) throw bad(o, op, "The beginningPadding length doesn't match the input rank.");
    if (ep.length !== r) throw bad(o, op, "The endingPadding length doesn't match the input rank.");
    var sh = [];
    for (var d = 0; d < r; d++) {
        if (mode === 'reflection' && (bp[d] >= X.shape[d] || ep[d] >= X.shape[d])) throw bad(o, op, 'The reflection padding is not less than the input size.');
        var dim = X.shape[d] + bp[d] + ep[d];
        if (!ulongOk(dim)) throw bad(o, op, 'The padding is too large.');
        sh.push(dim);
    }
    return node(this, o, op, [X], [{ type: X.type, shape: sh }], function (v) {
        var n = sizeOf(sh), out = new Float64Array(n), is = strides(X.shape), os = strides(sh);
        for (var i = 0; i < n; i++) {
            var k = 0, outside = false;
            for (var dd = 0; dd < r; dd++) {
                var c = (Math.floor(i / os[dd]) % sh[dd]) - bp[dd], L = X.shape[dd];
                if (c < 0 || c >= L) {
                    if (mode === 'constant') { outside = true; break; }
                    if (mode === 'edge') c = c < 0 ? 0 : L - 1;
                    else c = c < 0 ? -c : 2 * (L - 1) - c;
                }
                k += c * is[dd];
            }
            out[i] = outside ? val : v[0][k];
        }
        return [out];
    })[0];
});
def('split', function (x, splits, options) {
    var op = 'split';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input');
    var axis = o.axis === undefined ? 0 : ulong(o.axis, 'axis');
    var parts;
    if (isObj(splits)) parts = ulongSeq(splits, 'splits');
    else parts = ulong(splits, 'splits');
    limit(o, op, 'input', X);
    if (axis >= X.shape.length) throw bad(o, op, 'The axis is out of range.');
    var dim = X.shape[axis], sizes;
    if ((typeof parts === 'number' ? parts : parts.length) > 8192) throw bad(o, op, 'There are too many splits.');
    if (typeof parts === 'number') {
        if (parts === 0) throw bad(o, op, 'The splits number is 0.');
        if (dim % parts) throw bad(o, op, "The splits number doesn't divide the dimension.");
        sizes = [];
        for (var i = 0; i < parts; i++) sizes.push(dim / parts);
    } else {
        if (!parts.length) throw bad(o, op, 'The splits are empty.');
        if (parts.some(function (p) { return p === 0; })) throw bad(o, op, 'A split size is 0.');
        if (parts.reduce(function (a, b) { return a + b; }, 0) !== dim) throw bad(o, op, "The splits' sum doesn't match the dimension.");
        sizes = parts;
    }
    var outs = sizes.map(function (s) { var sh = X.shape.slice(); sh[axis] = s; return { type: X.type, shape: sh }; });
    return node(this, o, op, [X], outs, function (v) {
        var outer = sizeOf(X.shape.slice(0, axis)), inner = sizeOf(X.shape.slice(axis + 1)), off = 0;
        return sizes.map(function (s) {
            var out = new Float64Array(outer * s * inner);
            for (var p = 0; p < outer; p++) for (var k = 0; k < s * inner; k++) out[p * s * inner + k] = v[0][(p * dim + off) * inner + k];
            off += s;
            return out;
        });
    });
});
def('triangular', function (x, options) {
    var op = 'triangular';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input');
    var upper = bool(o.upper, true);
    var diag = 0;
    if (o.diagonal !== undefined) diag = longSeq([o.diagonal], 'diagonal')[0];
    limit(o, op, 'input', X);
    return node(this, o, op, [X], [{ type: X.type, shape: X.shape }], function (v) {
        var sh = X.shape, R = sh[sh.length - 2], C = sh[sh.length - 1], out = new Float64Array(v[0].length);
        for (var i = 0; i < out.length; i++) {
            var c = i % C, rr = Math.floor(i / C) % R, keep = upper ? c - rr >= diag : c - rr <= diag;
            out[i] = keep ? v[0][i] : 0;
        }
        return [out];
    })[0];
});

/* ---- gather / scatter ---- */
function wrapIdx(i, dim) { if (i < 0) i += dim; return i < 0 ? 0 : i >= dim ? dim - 1 : i; }
def('gather', function (x, indices, options) {
    var op = 'gather';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input'), I = opState(this, indices, o, op, 'indices');
    var axis = o.axis === undefined ? 0 : ulong(o.axis, 'axis');
    limit(o, op, 'input', X); limit(o, op, 'indices', I);
    if (axis >= X.shape.length) throw bad(o, op, 'The axis is out of range.');
    var sh = X.shape.slice(0, axis).concat(I.shape, X.shape.slice(axis + 1));
    if (sh.length > MAX_RANK) throw bad(o, op, 'The output rank is too large.');
    return node(this, o, op, [X, I], [{ type: X.type, shape: sh }], function (v) {
        var outer = sizeOf(X.shape.slice(0, axis)), dim = X.shape[axis], inner = sizeOf(X.shape.slice(axis + 1)), ni = v[1].length;
        var out = new Float64Array(outer * ni * inner);
        for (var p = 0; p < outer; p++) for (var j = 0; j < ni; j++) {
            var k = wrapIdx(v[1][j], dim);
            for (var q = 0; q < inner; q++) out[(p * ni + j) * inner + q] = v[0][(p * dim + k) * inner + q];
        }
        return [out];
    })[0];
});
def('gatherElements', function (x, indices, options) {
    var op = 'gatherElements';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input'), I = opState(this, indices, o, op, 'indices');
    var axis = o.axis === undefined ? 0 : ulong(o.axis, 'axis');
    limit(o, op, 'input', X); limit(o, op, 'indices', I);
    var r = X.shape.length;
    if (axis >= r) throw bad(o, op, 'The axis is out of range.');
    if (I.shape.length !== r) throw bad(o, op, "The indices rank doesn't match the input rank.");
    for (var d = 0; d < r; d++) if (d !== axis && I.shape[d] !== X.shape[d]) throw bad(o, op, "The indices shape doesn't match the input shape.");
    return node(this, o, op, [X, I], [{ type: X.type, shape: I.shape }], function (v) {
        var n = v[1].length, out = new Float64Array(n), is = strides(X.shape), os = strides(I.shape);
        for (var i = 0; i < n; i++) {
            var k = 0;
            for (var dd = 0; dd < r; dd++) {
                var c = Math.floor(i / os[dd]) % I.shape[dd];
                if (dd === axis) c = wrapIdx(v[1][i], X.shape[axis]);
                k += c * is[dd];
            }
            out[i] = v[0][k];
        }
        return [out];
    })[0];
});
def('gatherND', function (x, indices, options) {
    var op = 'gatherND';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input'), I = opState(this, indices, o, op, 'indices');
    limit(o, op, 'input', X); limit(o, op, 'indices', I);
    var k = I.shape[I.shape.length - 1];
    if (k > X.shape.length) throw bad(o, op, 'The indices last dimension is greater than the input rank.');
    var sh = I.shape.slice(0, -1).concat(X.shape.slice(k));
    if (sh.length > MAX_RANK) throw bad(o, op, 'The output rank is too large.');
    return node(this, o, op, [X, I], [{ type: X.type, shape: sh }], function (v) {
        var is = strides(X.shape), nIdx = sizeOf(I.shape.slice(0, -1)), inner = sizeOf(X.shape.slice(k)), out = new Float64Array(nIdx * inner);
        for (var j = 0; j < nIdx; j++) {
            var base = 0;
            for (var d = 0; d < k; d++) base += wrapIdx(v[1][j * k + d], X.shape[d]) * is[d];
            for (var q = 0; q < inner; q++) out[j * inner + q] = v[0][base + q];
        }
        return [out];
    })[0];
});
def('scatterElements', function (x, indices, updates, options) {
    var op = 'scatterElements';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input'), I = opState(this, indices, o, op, 'indices'), U = opState(this, updates, o, op, 'updates');
    var axis = o.axis === undefined ? 0 : ulong(o.axis, 'axis');
    limit(o, op, 'input', X); limit(o, op, 'indices', I); limit(o, op, 'updates', U);
    if (U.type !== X.type) throw bad(o, op, "The updates data type doesn't match the input's.");
    var r = X.shape.length;
    if (axis >= r) throw bad(o, op, 'The axis is out of range.');
    if (I.shape.length !== r) throw bad(o, op, "The indices rank doesn't match the input rank.");
    if (!sameShape(I.shape, U.shape)) throw bad(o, op, "The indices shape doesn't match the updates shape.");
    for (var d = 0; d < r; d++) if (d !== axis && I.shape[d] !== X.shape[d]) throw bad(o, op, "The indices shape doesn't match the input shape.");
    return node(this, o, op, [X, I, U], [{ type: X.type, shape: X.shape }], function (v) {
        var out = v[0].slice(), n = v[1].length, is = strides(X.shape), os = strides(I.shape);
        for (var i = 0; i < n; i++) {
            var k = 0;
            for (var dd = 0; dd < r; dd++) {
                var c = Math.floor(i / os[dd]) % I.shape[dd];
                if (dd === axis) c = wrapIdx(v[1][i], X.shape[axis]);
                k += c * is[dd];
            }
            out[k] = v[2][i];
        }
        return [out];
    })[0];
});
def('scatterND', function (x, indices, updates, options) {
    var op = 'scatterND';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input'), I = opState(this, indices, o, op, 'indices'), U = opState(this, updates, o, op, 'updates');
    limit(o, op, 'input', X); limit(o, op, 'indices', I); limit(o, op, 'updates', U);
    if (U.type !== X.type) throw bad(o, op, "The updates data type doesn't match the input's.");
    var k = I.shape[I.shape.length - 1];
    if (k > X.shape.length) throw bad(o, op, 'The indices last dimension is greater than the input rank.');
    var want = I.shape.slice(0, -1).concat(X.shape.slice(k));
    if (!sameShape(U.shape, want)) throw bad(o, op, 'The updates shape is invalid.');
    return node(this, o, op, [X, I, U], [{ type: X.type, shape: X.shape }], function (v) {
        var out = v[0].slice(), is = strides(X.shape), nIdx = sizeOf(I.shape.slice(0, -1)), inner = sizeOf(X.shape.slice(k));
        for (var j = 0; j < nIdx; j++) {
            var base = 0;
            for (var d = 0; d < k; d++) base += wrapIdx(v[1][j * k + d], X.shape[d]) * is[d];
            for (var q = 0; q < inner; q++) out[base + q] = v[2][j * inner + q];
        }
        return [out];
    })[0];
});

/* ---- matmul, gemm ---- */
function matmulVals(a, as, b, bs2, os) {
    var M = as[as.length - 2], K = as[as.length - 1], N = bs2[bs2.length - 1];
    var batch = os.slice(0, -2), nb = sizeOf(batch), out = new Float64Array(nb * M * N);
    var ma = bmap(batch, as.slice(0, -2)), mb = bmap(batch, bs2.slice(0, -2));
    for (var t = 0; t < nb; t++) {
        var ao = ma[t] * M * K, bo = mb[t] * K * N, oo = t * M * N;
        for (var i = 0; i < M; i++) for (var j = 0; j < N; j++) {
            var acc = 0;
            for (var k = 0; k < K; k++) acc += a[ao + i * K + k] * b[bo + k * N + j];
            out[oo + i * N + j] = acc;
        }
    }
    return out;
}
def('matmul', function (a, b, options) {
    var op = 'matmul';
    live(this, op);
    var o = opts0(options, op);
    var A = opState(this, a, o, op, 'a'), B = opState(this, b, o, op, 'b');
    if (A.type !== B.type) throw bad(o, op, "The input data types don't match.");
    limit(o, op, 'a', A); limit(o, op, 'b', B);
    var as = A.shape, bs2 = B.shape;
    if (as.length < 2 || bs2.length < 2) throw bad(o, op, 'The input rank is less than 2.');
    if (as[as.length - 1] !== bs2[bs2.length - 2]) throw bad(o, op, "The inner dimensions don't match.");
    var batch = bcast2(as.slice(0, -2), bs2.slice(0, -2));
    if (!batch) throw bad(o, op, "The batch dimensions aren't broadcastable.");
    var os = batch.concat([as[as.length - 2], bs2[bs2.length - 1]]);
    return node(this, o, op, [A, B], [{ type: A.type, shape: os }], function (v) { return [matmulVals(v[0], as, v[1], bs2, os)]; })[0];
});
def('gemm', function (a, b, options) {
    var op = 'gemm';
    live(this, op);
    var o = opts0(options, op);
    var A = opState(this, a, o, op, 'a'), B = opState(this, b, o, op, 'b'), Cc = optOperand(this, o, op, 'c');
    var alpha = floatOpt(o.alpha, 1, 'alpha'), beta = floatOpt(o.beta, 1, 'beta');
    var at = bool(o.aTranspose, false), bt = bool(o.bTranspose, false);
    if (A.type !== B.type) throw bad(o, op, "The input data types don't match.");
    limit(o, op, 'a', A); limit(o, op, 'b', B);
    if (A.shape.length !== 2 || B.shape.length !== 2) throw bad(o, op, 'The inputs are not 2-D.');
    var M = at ? A.shape[1] : A.shape[0], K = at ? A.shape[0] : A.shape[1], K2 = bt ? B.shape[1] : B.shape[0], N = bt ? B.shape[0] : B.shape[1];
    if (K !== K2) throw bad(o, op, "The inner dimensions don't match.");
    if (Cc) {
        if (Cc.type !== A.type) throw bad(o, op, "The c data type doesn't match.");
        limit(o, op, 'c', Cc);
        if (!unibcast(Cc.shape, [M, N])) throw bad(o, op, "c isn't broadcastable to the output shape.");
    }
    return node(this, o, op, [A, B, Cc], [{ type: A.type, shape: [M, N] }], function (v) {
        var av = at ? permute(v[0], A.shape, [1, 0]) : v[0], bv = bt ? permute(v[1], B.shape, [1, 0]) : v[1];
        var out = matmulVals(av, [M, K], bv, [K, N], [M, N]);
        var cv = v[2] ? expandTo(v[2], Cc.shape, [M, N]) : null;
        for (var i = 0; i < out.length; i++) out[i] = alpha * out[i] + (cv ? beta * cv[i] : 0);
        return [out];
    })[0];
});

/* ---- pooling ---- */
['averagePool2d', 'l2Pool2d', 'maxPool2d'].forEach(function (op) {
    def(op, function (x, options) {
        live(this, op);
        var o = opts0(options, op);
        var X = opState(this, x, o, op, 'input');
        var layout = enumOpt(o.layout, ['nchw', 'nhwc'], 'nchw', 'MLInputOperandLayout');
        var rounding = enumOpt(o.outputShapeRounding, ['floor', 'ceil'], 'floor', 'MLRoundingType');
        var win = len2(o.windowDimensions, 2, 'windowDimensions', o, op, null);
        var pad = len2(o.padding, 4, 'padding', o, op, [0, 0, 0, 0]);
        var st = len2(o.strides, 2, 'strides', o, op, [1, 1]);
        var dl = len2(o.dilations, 2, 'dilations', o, op, [1, 1]);
        var osz = len2(o.outputSizes, 2, 'outputSizes', o, op, null);
        limit(o, op, 'input', X);
        if (X.shape.length !== 4) throw bad(o, op, 'The input is not 4-D.');
        var xs = X.shape, N = xs[0], C = layout === 'nchw' ? xs[1] : xs[3], H = layout === 'nchw' ? xs[2] : xs[1], W = layout === 'nchw' ? xs[3] : xs[2];
        if (!win) win = [H, W];
        if (win[0] < 1 || win[1] < 1) throw bad(o, op, 'A window dimension is less than 1.');
        if (!ulongOk(win[0] * win[1])) throw bad(o, op, 'The window is too large.');
        if (st[0] < 1 || st[1] < 1) throw bad(o, op, 'A stride is less than 1.');
        if (dl[0] < 1 || dl[1] < 1) throw bad(o, op, 'A dilation is less than 1.');
        var dims = [[H, win[0], st[0], dl[0], pad[0], pad[1]], [W, win[1], st[1], dl[1], pad[2], pad[3]]].map(function (p, i) {
            var eff = (p[1] - 1) * p[3] + 1, padded = p[0] + p[4] + p[5];
            if (!ulongOk(padded)) throw bad(o, op, 'The padding is too large.');
            if (!ulongOk(eff)) throw bad(o, op, 'The dilated window is too large.');
            if (p[2] > padded) throw bad(o, op, 'A stride is larger than the padded input.');
            if (p[3] > padded) throw bad(o, op, 'A dilation is larger than the padded input.');
            if (eff > padded) throw bad(o, op, 'The dilated window is larger than the padded input.');
            var f = Math.floor((padded - eff) / p[2]) + 1, c = Math.ceil((padded - eff) / p[2]) + 1;
            if (osz) {
                if (osz[i] < 1) throw bad(o, op, 'An output size is not greater than 0.');
                if (osz[i] !== f && osz[i] !== c) throw bad(o, op, "The output sizes don't match the computed size.");
                return osz[i];
            }
            var r = rounding === 'floor' ? f : c;
            if (r < 1) throw bad(o, op, 'The output size is 0.');
            return r;
        });
        var oh = dims[0], ow = dims[1], osh = layout === 'nchw' ? [N, C, oh, ow] : [N, oh, ow, C];
        return node(this, o, op, [X], [{ type: X.type, shape: osh }], function (v) {
            var xin = layout === 'nhwc' ? permute(v[0], xs, [0, 3, 1, 2]) : v[0], out = new Float64Array(N * C * oh * ow);
            for (var n = 0; n < N; n++) for (var c = 0; c < C; c++) for (var y = 0; y < oh; y++) for (var xx = 0; xx < ow; xx++) {
                var acc = op === 'maxPool2d' ? -Infinity : 0, cnt = 0;
                for (var kh = 0; kh < win[0]; kh++) {
                    var iy = y * st[0] + kh * dl[0] - pad[0];
                    if (iy < 0 || iy >= H) continue;
                    for (var kw = 0; kw < win[1]; kw++) {
                        var ix = xx * st[1] + kw * dl[1] - pad[2];
                        if (ix < 0 || ix >= W) continue;
                        var e = xin[((n * C + c) * H + iy) * W + ix];
                        if (op === 'maxPool2d') { if (e > acc || e !== e) acc = e; }
                        else if (op === 'l2Pool2d') acc += e * e;
                        else acc += e;
                        cnt++;
                    }
                }
                if (!cnt) acc = 0;
                else if (op === 'averagePool2d') acc = acc / cnt;
                else if (op === 'l2Pool2d') acc = Math.sqrt(acc);
                out[((n * C + c) * oh + y) * ow + xx] = acc;
            }
            if (layout === 'nhwc') out = permute(out, [N, C, oh, ow], [0, 2, 3, 1]);
            return [out];
        })[0];
    });
});

/* ---- prelu, softmax, where ---- */
def('prelu', function (x, slope, options) {
    var op = 'prelu';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input'), S = opState(this, slope, o, op, 'slope');
    if (S.type !== X.type) throw bad(o, op, "The slope data type doesn't match the input's.");
    limit(o, op, 'input', X); limit(o, op, 'slope', S);
    var sh = bcast2(X.shape, S.shape);
    if (!sh) throw bad(o, op, "The slope isn't broadcastable to the input.");
    return node(this, o, op, [X, S], [{ type: X.type, shape: sh }], function (v) {
        var ma = bmap(sh, X.shape), mb = bmap(sh, S.shape), out = new Float64Array(ma.length);
        for (var i = 0; i < out.length; i++) { var e = v[0][ma[i]]; out[i] = e < 0 ? e * v[1][mb[i]] : e; }
        return [out];
    })[0];
});
def('softmax', function (x, axis, options) {
    var op = 'softmax';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input');
    axis = axisArg(axis, 'axis');
    limit(o, op, 'input', X);
    if (axis >= X.shape.length) throw bad(o, op, 'The axis is out of range.');
    return node(this, o, op, [X], [{ type: X.type, shape: X.shape }], function (v) {
        var sh = X.shape, outer = sizeOf(sh.slice(0, axis)), len = sh[axis], inner = sizeOf(sh.slice(axis + 1)), out = new Float64Array(v[0].length);
        for (var p = 0; p < outer; p++) for (var q = 0; q < inner; q++) {
            var mx = -Infinity, s = 0, k;
            for (k = 0; k < len; k++) mx = Math.max(mx, v[0][(p * len + k) * inner + q]);
            for (k = 0; k < len; k++) s += Math.exp(v[0][(p * len + k) * inner + q] - mx);
            for (k = 0; k < len; k++) out[(p * len + k) * inner + q] = Math.exp(v[0][(p * len + k) * inner + q] - mx) / s;
        }
        return [out];
    })[0];
});
def('where', function (condition, trueValue, falseValue, options) {
    var op = 'where';
    live(this, op);
    var o = opts0(options, op);
    var Cn = opState(this, condition, o, op, 'condition'), T = opState(this, trueValue, o, op, 'trueValue'), F = opState(this, falseValue, o, op, 'falseValue');
    limit(o, op, 'condition', Cn); limit(o, op, 'trueValue', T); limit(o, op, 'falseValue', F);
    if (T.type !== F.type) throw bad(o, op, "The value data types don't match.");
    var sh = bcast2(T.shape, F.shape);
    sh = sh && bcast2(sh, Cn.shape);
    if (!sh) throw bad(o, op, "The shapes aren't broadcastable.");
    return node(this, o, op, [Cn, T, F], [{ type: T.type, shape: sh }], function (v) {
        var mc = bmap(sh, Cn.shape), mt = bmap(sh, T.shape), mf = bmap(sh, F.shape), out = new Float64Array(mc.length);
        for (var i = 0; i < out.length; i++) out[i] = v[0][mc[i]] ? v[1][mt[i]] : v[2][mf[i]];
        return [out];
    })[0];
});

/* ---- reductions ---- */
var RED = {
    reduceL1: [0, function (a, x) { return a + Math.abs(x); }, null],
    reduceL2: [0, function (a, x) { return a + x * x; }, Math.sqrt],
    reduceLogSum: [0, function (a, x) { return a + x; }, Math.log],
    reduceLogSumExp: [0, function (a, x) { return a + Math.exp(x); }, Math.log],
    reduceMax: [-Infinity, function (a, x) { return x > a || x !== x ? x : a; }, null],
    reduceMean: [0, function (a, x) { return a + x; }, 'mean'],
    reduceMin: [Infinity, function (a, x) { return x < a || x !== x ? x : a; }, null],
    reduceProduct: [1, function (a, x) { return a * x; }, null],
    reduceSum: [0, function (a, x) { return a + x; }, null],
    reduceSumSquare: [0, function (a, x) { return a + x * x; }, null]
};
Object.keys(RED).forEach(function (op) {
    var R = RED[op];
    def(op, function (x, options) {
        live(this, op);
        var o = opts0(options, op);
        var X = opState(this, x, o, op, 'input');
        var r = X.shape.length, all = [];
        for (var i = 0; i < r; i++) all.push(i);
        var axes = axesOpt(o, op, r, all);
        var keep = bool(o.keepDimensions, false);
        limit(o, op, 'input', X);
        var sh = [], kept = [];
        for (var d = 0; d < r; d++) {
            if (axes.indexOf(d) >= 0) { if (keep) sh.push(1); }
            else { sh.push(X.shape[d]); kept.push(d); }
        }
        return node(this, o, op, [X], [{ type: X.type, shape: sh }], function (v) {
            var xs = X.shape, n = v[0].length, st = strides(xs), no = 1;
            kept.forEach(function (d) { no *= xs[d]; });
            var acc = new Float64Array(no).fill(R[0]), cnt = n / no;
            for (var i = 0; i < n; i++) {
                var k = 0;
                for (var j = 0; j < kept.length; j++) k = k * xs[kept[j]] + Math.floor(i / st[kept[j]]) % xs[kept[j]];
                acc[k] = R[1](acc[k], v[0][i]);
            }
            if (op === 'reduceMax' || op === 'reduceMin') { if (n === 0) acc.fill(0); }
            if (R[2] === 'mean') for (var q = 0; q < no; q++) acc[q] /= cnt;
            else if (R[2]) for (var q2 = 0; q2 < no; q2++) acc[q2] = R[2](acc[q2]);
            return [acc];
        })[0];
    });
});

/* ---- resample2d ---- */
def('resample2d', function (x, options) {
    var op = 'resample2d';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input');
    var mode = enumOpt(o.mode, ['nearest-neighbor', 'linear'], 'nearest-neighbor', 'MLInterpolationMode');
    var scales = null;
    if (o.scales !== undefined) {
        if (!isObj(o.scales)) throw TE('scales is not a sequence.');
        scales = Array.from(o.scales).map(function (s) { return floatOpt(s, 0, 'scales'); });
    }
    var sizes = o.sizes === undefined ? null : ulongSeq(o.sizes, 'sizes');
    var axes = o.axes === undefined ? [2, 3] : ulongSeq(o.axes, 'axes');
    limit(o, op, 'input', X);
    if (scales && scales.length !== 2) throw bad(o, op, 'The length of scales is not 2.');
    if (scales && (scales[0] <= 0 || scales[1] <= 0)) throw bad(o, op, 'A scale is not greater than 0.');
    if (sizes && sizes.length !== 2) throw bad(o, op, 'The length of sizes is not 2.');
    if (sizes && (sizes[0] < 1 || sizes[1] < 1)) throw bad(o, op, 'A size is not greater than 0.');
    if (axes.length !== 2) throw bad(o, op, 'The length of axes is not 2.');
    if (axes[0] === axes[1]) throw bad(o, op, 'The axes are the same.');
    if (axes[0] >= X.shape.length || axes[1] >= X.shape.length) throw bad(o, op, 'An axis is out of range.');
    var sh = X.shape.slice();
    for (var i = 0; i < 2; i++) {
        var d = sizes ? sizes[i] : Math.floor(X.shape[axes[i]] * (scales ? scales[i] : 1));
        if (!(d >= 1)) throw bad(o, op, 'An output size is 0.');
        if (!ulongOk(d)) throw bad(o, op, 'An output size is too large.');
        sh[axes[i]] = d;
    }
    var sc = [0, 1].map(function (i) { return sizes ? sh[axes[i]] / X.shape[axes[i]] : (scales ? scales[i] : 1); });
    return node(this, o, op, [X], [{ type: X.type, shape: sh }], function (v) {
        var xs = X.shape, n = sizeOf(sh), out = new Float64Array(n), is = strides(xs), os = strides(sh), r = xs.length;
        for (var q = 0; q < n; q++) {
            var base = 0, src = [0, 0];
            for (var d2 = 0; d2 < r; d2++) {
                var c = Math.floor(q / os[d2]) % sh[d2], ai = axes.indexOf(d2);
                if (ai < 0) base += c * is[d2]; else src[ai] = c;
            }
            if (mode === 'nearest-neighbor') {
                var k = base;
                for (var a = 0; a < 2; a++) {
                    var L = xs[axes[a]], cc = Math.min(L - 1, Math.max(0, (src[a] + 0.5) * L / sh[axes[a]] - 0.5)), s = Math.ceil(cc - 0.5);
                    k += Math.min(L - 1, Math.max(0, s)) * is[axes[a]];
                }
                out[q] = v[0][k];
            } else {
                var lo = [], hi = [], fr = [];
                for (var a2 = 0; a2 < 2; a2++) {
                    var L2 = xs[axes[a2]], f = (src[a2] + 0.5) / sc[a2] - 0.5;
                    if (f < 0) f = 0;
                    if (f > L2 - 1) f = L2 - 1;
                    var l = Math.floor(f);
                    lo.push(l); hi.push(Math.min(L2 - 1, l + 1)); fr.push(f - l);
                }
                var s0 = is[axes[0]], s1 = is[axes[1]];
                var v00 = v[0][base + lo[0] * s0 + lo[1] * s1], v01 = v[0][base + lo[0] * s0 + hi[1] * s1];
                var v10 = v[0][base + hi[0] * s0 + lo[1] * s1], v11 = v[0][base + hi[0] * s0 + hi[1] * s1];
                out[q] = (v00 * (1 - fr[1]) + v01 * fr[1]) * (1 - fr[0]) + (v10 * (1 - fr[1]) + v11 * fr[1]) * fr[0];
            }
        }
        return [out];
    })[0];
});

/* ================================================================ recurrent networks */
function readActs(o, op, n, dflt) {
    if (o.activations === undefined) return dflt;
    if (!isObj(o.activations) || typeof o.activations[Symbol.iterator] !== 'function') throw TE('activations is not a sequence.');
    var a = Array.from(o.activations).map(function (s) { return enumOpt(s, ACTS, 'tanh', 'MLRecurrentNetworkActivation'); });
    if (a.length !== n) throw bad(o, op, 'The size of activations is not ' + n + '.');
    return a;
}
function want(o, op, s, what, X, shape) {
    if (!s) return;
    if (s.type !== X.type) throw bad(o, op, 'The ' + what + " data type doesn't match the input's.");
    if (!sameShape(s.shape, shape)) throw bad(o, op, 'The ' + what + ' shape is not [' + shape + '].');
}
function ulongArg(v, what, o, op) {
    var x = ulong(v, what);
    if (x === 0) throw bad(o, op, what + ' is 0.');
    return x;
}
/* (one GRU step: x [B,I], weights at offsets, hidden [B,H]) */
function gruStep(x, B, I, H, w, wo, r, ro, b, bo, rb, rbo, h, resetAfter, zrn, f, g) {
    var Z = zrn ? 0 : 1, Rg = zrn ? 1 : 0, Ng = 2, out = new Float64Array(B * H);
    function dotX(gate, bi, j) { var s = 0, row = wo + (gate * H + j) * I; for (var k = 0; k < I; k++) s += x[bi * I + k] * w[row + k]; return s; }
    function dotH(gate, bi, j, hv) { var s = 0, row = ro + (gate * H + j) * H; for (var k = 0; k < H; k++) s += hv[bi * H + k] * r[row + k]; return s; }
    for (var bi = 0; bi < B; bi++) {
        var rv = new Float64Array(H), zv = new Float64Array(H), j;
        for (j = 0; j < H; j++) {
            zv[j] = f(dotX(Z, bi, j) + (b ? b[bo + Z * H + j] : 0) + dotH(Z, bi, j, h) + (rb ? rb[rbo + Z * H + j] : 0));
            rv[j] = f(dotX(Rg, bi, j) + (b ? b[bo + Rg * H + j] : 0) + dotH(Rg, bi, j, h) + (rb ? rb[rbo + Rg * H + j] : 0));
        }
        var rh = null;
        if (!resetAfter) { rh = new Float64Array(B * H); for (j = 0; j < H; j++) rh[bi * H + j] = rv[j] * h[bi * H + j]; }
        for (j = 0; j < H; j++) {
            var nx = dotX(Ng, bi, j) + (b ? b[bo + Ng * H + j] : 0), n;
            if (resetAfter) n = g(nx + rv[j] * (dotH(Ng, bi, j, h) + (rb ? rb[rbo + Ng * H + j] : 0)));
            else n = g(nx + dotH(Ng, bi, j, rh) + (rb ? rb[rbo + Ng * H + j] : 0));
            out[bi * H + j] = (1 - zv[j]) * n + zv[j] * h[bi * H + j];
        }
    }
    return out;
}
/* (one LSTM step: [hidden, cell]) */
function lstmStep(x, B, I, H, w, wo, r, ro, b, bo, rb, rbo, p, po, h, c, iofg, f, g, hf) {
    var Gi = 0, Go = iofg ? 1 : 3, Gf = iofg ? 2 : 1, Gg = iofg ? 3 : 2;
    var nh = new Float64Array(B * H), nc = new Float64Array(B * H);
    function pre(gate, bi, j) {
        var s = (b ? b[bo + gate * H + j] : 0) + (rb ? rb[rbo + gate * H + j] : 0), row = wo + (gate * H + j) * I, k;
        for (k = 0; k < I; k++) s += x[bi * I + k] * w[row + k];
        row = ro + (gate * H + j) * H;
        for (k = 0; k < H; k++) s += h[bi * H + k] * r[row + k];
        return s;
    }
    for (var bi = 0; bi < B; bi++) for (var j = 0; j < H; j++) {
        var cv = c[bi * H + j];
        var ig = f(pre(Gi, bi, j) + (p ? p[po + j] * cv : 0));
        var fg = f(pre(Gf, bi, j) + (p ? p[po + 2 * H + j] * cv : 0));
        var gg = g(pre(Gg, bi, j));
        var c2 = fg * cv + ig * gg;
        var og = f(pre(Go, bi, j) + (p ? p[po + H + j] * c2 : 0));
        nc[bi * H + j] = c2;
        nh[bi * H + j] = og * hf(c2);
    }
    return [nh, nc];
}
function floatCheck(o, op, list) {
    list.forEach(function (p) { if (p[0]) limit(o, op, p[1], p[0]); });
}
def('gruCell', function (x, weight, recurrentWeight, hiddenState, hiddenSize, options) {
    var op = 'gruCell';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input'), W = opState(this, weight, o, op, 'weight'), R = opState(this, recurrentWeight, o, op, 'recurrentWeight'), Hs = opState(this, hiddenState, o, op, 'hiddenState');
    var Bi = optOperand(this, o, op, 'bias'), RB = optOperand(this, o, op, 'recurrentBias');
    var H = ulongArg(hiddenSize, 'hiddenSize', o, op);
    var resetAfter = bool(o.resetAfter, true), layout = enumOpt(o.layout, ['zrn', 'rzn'], 'zrn', 'MLGruWeightLayout');
    var acts = readActs(o, op, 2, ['sigmoid', 'tanh']);
    if (!ulongOk(3 * H) || !ulongOk(H * H * 3)) throw bad(o, op, 'hiddenSize is too large.');
    floatCheck(o, op, [[X, 'input'], [W, 'weight'], [R, 'recurrentWeight'], [Hs, 'hiddenState'], [Bi, 'bias'], [RB, 'recurrentBias']]);
    var B = X.shape[0], I = X.shape[1];
    want(o, op, W, 'weight', X, [3 * H, I]);
    want(o, op, R, 'recurrentWeight', X, [3 * H, H]);
    want(o, op, Hs, 'hiddenState', X, [B, H]);
    want(o, op, Bi, 'bias', X, [3 * H]);
    want(o, op, RB, 'recurrentBias', X, [3 * H]);
    var f = actFn(acts[0]), g = actFn(acts[1]);
    return node(this, o, op, [X, W, R, Hs, Bi, RB], [{ type: X.type, shape: [B, H] }], function (v) {
        return [gruStep(v[0], B, I, H, v[1], 0, v[2], 0, v[4], 0, v[5], 0, v[3], resetAfter, layout === 'zrn', f, g)];
    })[0];
});
def('gru', function (x, weight, recurrentWeight, steps, hiddenSize, options) {
    var op = 'gru';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input'), W = opState(this, weight, o, op, 'weight'), R = opState(this, recurrentWeight, o, op, 'recurrentWeight');
    var Bi = optOperand(this, o, op, 'bias'), RB = optOperand(this, o, op, 'recurrentBias'), H0 = optOperand(this, o, op, 'initialHiddenState');
    var S = ulongArg(steps, 'steps', o, op), H = ulongArg(hiddenSize, 'hiddenSize', o, op);
    var resetAfter = bool(o.resetAfter, true), seq = bool(o.returnSequence, false);
    var dir = enumOpt(o.direction, ['forward', 'backward', 'both'], 'forward', 'MLRecurrentNetworkDirection');
    var layout = enumOpt(o.layout, ['zrn', 'rzn'], 'zrn', 'MLGruWeightLayout');
    var acts = readActs(o, op, 2, ['sigmoid', 'tanh']);
    if (!ulongOk(3 * H) || !ulongOk(H * H * 3)) throw bad(o, op, 'hiddenSize is too large.');
    floatCheck(o, op, [[X, 'input'], [W, 'weight'], [R, 'recurrentWeight'], [Bi, 'bias'], [RB, 'recurrentBias'], [H0, 'initialHiddenState']]);
    if (X.shape[0] !== S) throw bad(o, op, "input.shape[0] doesn't match steps.");
    var nd = dir === 'both' ? 2 : 1, B = X.shape[1], I = X.shape[2];
    want(o, op, W, 'weight', X, [nd, 3 * H, I]);
    want(o, op, R, 'recurrentWeight', X, [nd, 3 * H, H]);
    want(o, op, Bi, 'bias', X, [nd, 3 * H]);
    want(o, op, RB, 'recurrentBias', X, [nd, 3 * H]);
    want(o, op, H0, 'initialHiddenState', X, [nd, B, H]);
    var outs = [{ type: X.type, shape: [nd, B, H] }];
    outLimit(o, op, X.type, [S, nd, B, H]);
    if (seq) outs.push({ type: X.type, shape: [S, nd, B, H] });
    var f = actFn(acts[0]), g = actFn(acts[1]);
    return node(this, o, op, [X, W, R, Bi, RB, H0], outs, function (v) {
        var hs = [], seqv = seq ? new Float64Array(S * nd * B * H) : null;
        for (var d = 0; d < nd; d++) hs.push(v[5] ? v[5].slice(d * B * H, (d + 1) * B * H) : new Float64Array(B * H));
        for (var t = 0; t < S; t++) for (var d2 = 0; d2 < nd; d2++) {
            var back = d2 === 1 || dir === 'backward', ts = back ? S - 1 - t : t;
            var xt = v[0].subarray(ts * B * I, (ts + 1) * B * I);
            hs[d2] = gruStep(xt, B, I, H, v[1], d2 * 3 * H * I, v[2], d2 * 3 * H * H, v[3], d2 * 3 * H, v[4], d2 * 3 * H, hs[d2], resetAfter, layout === 'zrn', f, g);
            if (seqv) seqv.set(hs[d2], (ts * nd + d2) * B * H);
        }
        var last = new Float64Array(nd * B * H);
        for (var d3 = 0; d3 < nd; d3++) last.set(hs[d3], d3 * B * H);
        return seq ? [last, seqv] : [last];
    });
});
def('lstmCell', function (x, weight, recurrentWeight, hiddenState, cellState, hiddenSize, options) {
    var op = 'lstmCell';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input'), W = opState(this, weight, o, op, 'weight'), R = opState(this, recurrentWeight, o, op, 'recurrentWeight');
    var Hs = opState(this, hiddenState, o, op, 'hiddenState'), Cs = opState(this, cellState, o, op, 'cellState');
    var Bi = optOperand(this, o, op, 'bias'), RB = optOperand(this, o, op, 'recurrentBias'), PW = optOperand(this, o, op, 'peepholeWeight');
    var H = ulongArg(hiddenSize, 'hiddenSize', o, op);
    var layout = enumOpt(o.layout, ['iofg', 'ifgo'], 'iofg', 'MLLstmWeightLayout');
    var acts = readActs(o, op, 3, ['sigmoid', 'tanh', 'tanh']);
    if (!ulongOk(4 * H) || !ulongOk(H * H * 4)) throw bad(o, op, 'hiddenSize is too large.');
    floatCheck(o, op, [[X, 'input'], [W, 'weight'], [R, 'recurrentWeight'], [Hs, 'hiddenState'], [Cs, 'cellState'], [Bi, 'bias'], [RB, 'recurrentBias'], [PW, 'peepholeWeight']]);
    var B = X.shape[0], I = X.shape[1];
    want(o, op, W, 'weight', X, [4 * H, I]);
    want(o, op, R, 'recurrentWeight', X, [4 * H, H]);
    want(o, op, Hs, 'hiddenState', X, [B, H]);
    want(o, op, Cs, 'cellState', X, [B, H]);
    want(o, op, Bi, 'bias', X, [4 * H]);
    want(o, op, RB, 'recurrentBias', X, [4 * H]);
    want(o, op, PW, 'peepholeWeight', X, [3 * H]);
    var f = actFn(acts[0]), g = actFn(acts[1]), hf = actFn(acts[2]);
    return node(this, o, op, [X, W, R, Hs, Cs, Bi, RB, PW], [{ type: X.type, shape: [B, H] }, { type: X.type, shape: [B, H] }], function (v) {
        return lstmStep(v[0], B, I, H, v[1], 0, v[2], 0, v[5], 0, v[6], 0, v[7], 0, v[3], v[4], layout === 'iofg', f, g, hf);
    });
});
def('lstm', function (x, weight, recurrentWeight, steps, hiddenSize, options) {
    var op = 'lstm';
    live(this, op);
    var o = opts0(options, op);
    var X = opState(this, x, o, op, 'input'), W = opState(this, weight, o, op, 'weight'), R = opState(this, recurrentWeight, o, op, 'recurrentWeight');
    var Bi = optOperand(this, o, op, 'bias'), RB = optOperand(this, o, op, 'recurrentBias'), PW = optOperand(this, o, op, 'peepholeWeight');
    var H0 = optOperand(this, o, op, 'initialHiddenState'), C0 = optOperand(this, o, op, 'initialCellState');
    var S = ulongArg(steps, 'steps', o, op), H = ulongArg(hiddenSize, 'hiddenSize', o, op);
    var seq = bool(o.returnSequence, false);
    var dir = enumOpt(o.direction, ['forward', 'backward', 'both'], 'forward', 'MLRecurrentNetworkDirection');
    var layout = enumOpt(o.layout, ['iofg', 'ifgo'], 'iofg', 'MLLstmWeightLayout');
    var acts = readActs(o, op, 3, ['sigmoid', 'tanh', 'tanh']);
    if (!ulongOk(4 * H) || !ulongOk(H * H * 4)) throw bad(o, op, 'hiddenSize is too large.');
    floatCheck(o, op, [[X, 'input'], [W, 'weight'], [R, 'recurrentWeight'], [Bi, 'bias'], [RB, 'recurrentBias'], [PW, 'peepholeWeight'], [H0, 'initialHiddenState'], [C0, 'initialCellState']]);
    if (X.shape[0] !== S) throw bad(o, op, "input.shape[0] doesn't match steps.");
    var nd = dir === 'both' ? 2 : 1, B = X.shape[1], I = X.shape[2];
    want(o, op, W, 'weight', X, [nd, 4 * H, I]);
    want(o, op, R, 'recurrentWeight', X, [nd, 4 * H, H]);
    want(o, op, Bi, 'bias', X, [nd, 4 * H]);
    want(o, op, RB, 'recurrentBias', X, [nd, 4 * H]);
    want(o, op, PW, 'peepholeWeight', X, [nd, 3 * H]);
    want(o, op, H0, 'initialHiddenState', X, [nd, B, H]);
    want(o, op, C0, 'initialCellState', X, [nd, B, H]);
    var outs = [{ type: X.type, shape: [nd, B, H] }, { type: X.type, shape: [nd, B, H] }];
    outLimit(o, op, X.type, [S, nd, B, H]);
    if (seq) outs.push({ type: X.type, shape: [S, nd, B, H] });
    var f = actFn(acts[0]), g = actFn(acts[1]), hf = actFn(acts[2]);
    return node(this, o, op, [X, W, R, Bi, RB, PW, H0, C0], outs, function (v) {
        var hs = [], cs = [], seqv = seq ? new Float64Array(S * nd * B * H) : null;
        for (var d = 0; d < nd; d++) {
            hs.push(v[6] ? v[6].slice(d * B * H, (d + 1) * B * H) : new Float64Array(B * H));
            cs.push(v[7] ? v[7].slice(d * B * H, (d + 1) * B * H) : new Float64Array(B * H));
        }
        for (var t = 0; t < S; t++) for (var d2 = 0; d2 < nd; d2++) {
            var back = d2 === 1 || dir === 'backward', ts = back ? S - 1 - t : t;
            var xt = v[0].subarray(ts * B * I, (ts + 1) * B * I);
            var r = lstmStep(xt, B, I, H, v[1], d2 * 4 * H * I, v[2], d2 * 4 * H * H, v[3], d2 * 4 * H, v[4], d2 * 4 * H, v[5], d2 * 3 * H, hs[d2], cs[d2], layout === 'iofg', f, g, hf);
            hs[d2] = r[0]; cs[d2] = r[1];
            if (seqv) seqv.set(hs[d2], (ts * nd + d2) * B * H);
        }
        var lh = new Float64Array(nd * B * H), lc = new Float64Array(nd * B * H);
        for (var d3 = 0; d3 < nd; d3++) { lh.set(hs[d3], d3 * B * H); lc.set(cs[d3], d3 * B * H); }
        return seq ? [lh, lc, seqv] : [lh, lc];
    });
});

/* ---- the GPU interop (no WebGPU here) ---- */
methods(MLContext.prototype, {
    createExportableTensor: function (desc, device) { return Promise.reject(TE("Failed to execute 'createExportableTensor' on 'MLContext': parameter 2 is not of type 'GPUDevice'.")); },
    exportToGPU: function (tensor) { throw TE("Failed to execute 'exportToGPU' on 'MLContext': The tensor is not exportable."); }
});

/* (each operation's length: its required arguments, WebIDL 3.7.6) */
var LENGTHS = {"ML.createContext":0,"MLContext.dispatch":3,"MLContext.createTensor":1,"MLContext.createExportableTensor":2,"MLContext.createConstantTensor":2,"MLContext.readTensor":1,"MLContext.writeTensor":2,"MLContext.exportToGPU":1,"MLContext.opSupportLimits":0,"MLContext.destroy":0,"MLGraph.destroy":0,"MLTensor.destroy":0,"MLGraphBuilder.input":2,"MLGraphBuilder.constant":1,"MLGraphBuilder.build":1,"MLGraphBuilder.constructor":1,"MLGraphBuilder.argMin":2,"MLGraphBuilder.argMax":2,"MLGraphBuilder.batchNormalization":3,"MLGraphBuilder.cast":2,"MLGraphBuilder.clamp":1,"MLGraphBuilder.concat":2,"MLGraphBuilder.conv2d":2,"MLGraphBuilder.convTranspose2d":2,"MLGraphBuilder.cumulativeSum":2,"MLGraphBuilder.add":2,"MLGraphBuilder.sub":2,"MLGraphBuilder.mul":2,"MLGraphBuilder.div":2,"MLGraphBuilder.max":2,"MLGraphBuilder.min":2,"MLGraphBuilder.pow":2,"MLGraphBuilder.equal":2,"MLGraphBuilder.notEqual":2,"MLGraphBuilder.greater":2,"MLGraphBuilder.greaterOrEqual":2,"MLGraphBuilder.lesser":2,"MLGraphBuilder.lesserOrEqual":2,"MLGraphBuilder.logicalNot":1,"MLGraphBuilder.logicalAnd":2,"MLGraphBuilder.logicalOr":2,"MLGraphBuilder.logicalXor":2,"MLGraphBuilder.isNaN":1,"MLGraphBuilder.isInfinite":1,"MLGraphBuilder.abs":1,"MLGraphBuilder.ceil":1,"MLGraphBuilder.cos":1,"MLGraphBuilder.erf":1,"MLGraphBuilder.exp":1,"MLGraphBuilder.floor":1,"MLGraphBuilder.identity":1,"MLGraphBuilder.log":1,"MLGraphBuilder.neg":1,"MLGraphBuilder.reciprocal":1,"MLGraphBuilder.roundEven":1,"MLGraphBuilder.sin":1,"MLGraphBuilder.sign":1,"MLGraphBuilder.sqrt":1,"MLGraphBuilder.tan":1,"MLGraphBuilder.dequantizeLinear":3,"MLGraphBuilder.quantizeLinear":3,"MLGraphBuilder.elu":1,"MLGraphBuilder.expand":2,"MLGraphBuilder.gather":2,"MLGraphBuilder.gatherElements":2,"MLGraphBuilder.gatherND":2,"MLGraphBuilder.gelu":1,"MLGraphBuilder.gemm":2,"MLGraphBuilder.gru":5,"MLGraphBuilder.gruCell":5,"MLGraphBuilder.hardSigmoid":1,"MLGraphBuilder.hardSwish":1,"MLGraphBuilder.instanceNormalization":1,"MLGraphBuilder.layerNormalization":1,"MLGraphBuilder.leakyRelu":1,"MLGraphBuilder.linear":1,"MLGraphBuilder.lstm":5,"MLGraphBuilder.lstmCell":6,"MLGraphBuilder.matmul":2,"MLGraphBuilder.pad":3,"MLGraphBuilder.averagePool2d":1,"MLGraphBuilder.l2Pool2d":1,"MLGraphBuilder.maxPool2d":1,"MLGraphBuilder.prelu":2,"MLGraphBuilder.reduceL1":1,"MLGraphBuilder.reduceL2":1,"MLGraphBuilder.reduceLogSum":1,"MLGraphBuilder.reduceLogSumExp":1,"MLGraphBuilder.reduceMax":1,"MLGraphBuilder.reduceMean":1,"MLGraphBuilder.reduceMin":1,"MLGraphBuilder.reduceProduct":1,"MLGraphBuilder.reduceSum":1,"MLGraphBuilder.reduceSumSquare":1,"MLGraphBuilder.relu":1,"MLGraphBuilder.resample2d":1,"MLGraphBuilder.reshape":2,"MLGraphBuilder.reverse":1,"MLGraphBuilder.scatterElements":3,"MLGraphBuilder.scatterND":3,"MLGraphBuilder.sigmoid":1,"MLGraphBuilder.slice":3,"MLGraphBuilder.softmax":2,"MLGraphBuilder.softplus":1,"MLGraphBuilder.softsign":1,"MLGraphBuilder.split":2,"MLGraphBuilder.tanh":1,"MLGraphBuilder.tile":2,"MLGraphBuilder.transpose":1,"MLGraphBuilder.triangular":1,"MLGraphBuilder.where":3};
var IFACES = { ML: ML, MLContext: MLContext, MLGraph: MLGraph, MLTensor: MLTensor, MLGraphBuilder: MLGraphBuilder, MLOperand: MLOperand };
Object.keys(LENGTHS).forEach(function (k) {
    var p = k.split('.'), C = IFACES[p[0]];
    if (!C) return;
    var f = p[1] === 'constructor' ? C : Object.getOwnPropertyDescriptor(C.prototype, p[1]) && C.prototype[p[1]];
    if (typeof f !== 'function') return;
    var n = LENGTHS[k];
    if (p[1] !== 'constructor' && n > 0) {
        var orig = f, prom = /^(createContext|createTensor|createExportableTensor|createConstantTensor|readTensor|build)$/.test(p[1]);
        f = function () {
            if (arguments.length < n) {
                var e = TE("Failed to execute '" + p[1] + "' on '" + p[0] + "': " + n + ' argument' + (n > 1 ? 's' : '') + ' required, but only ' + arguments.length + ' present.');
                if (prom) return Promise.reject(e);
                throw e;
            }
            return orig.apply(this, arguments);
        };
        Object.defineProperty(f, 'name', { value: p[1] });
        Object.defineProperty(C.prototype, p[1], { value: f, writable: true, enumerable: true, configurable: true });
    }
    Object.defineProperty(f, 'length', { value: n, configurable: true });
});

})(typeof globalThis !== 'undefined' ? globalThis : this, typeof window !== 'undefined' ? window : undefined);
