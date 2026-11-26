/*
 * webaudio_impl.js - the Web Audio API (W3C) behind the interfaces tools/idl_gen.js makes of interfaces/webaudio.idl:
 * contexts, AudioBuffer, AudioParam automation, the node graph with its channel mixing, and rendering in render
 * quanta (OfflineAudioContext's startRendering, suspend and resume; a realtime AudioContext renders nowhere, on a
 * timer, as time passes).  tools/idl_apis_build.js webaudio makes webaudio.js of it.
 */
var TE = function (m) { return new TypeError(m); };
var DE = function (name, m) { return new global.DOMException(m, name); };
var isObj = function (x) { return x !== null && (typeof x === 'object' || typeof x === 'function'); };
var R = null;
var Q = 128;                      /* (the render quantum) */
var FEED_N = 1 << 16;             /* (a MediaStream's audio kept for the contexts it feeds, samples: a power of two) */
var FLT_MAX = 3.4028234663852886e38;

/* ---- conversions ---- */
function fl(v, what) {
    var x = Math.fround(Number(v));
    if (!isFinite(x)) throw TE(what + ' is not a finite floating-point value.');
    return x;
}
function dbl(v, what) {
    var x = Number(v);
    if (!isFinite(x)) throw TE(what + ' is not a finite floating-point value.');
    return x;
}
function ulong(v, what) {
    var x = Number(v);
    if (!isFinite(x)) x = 0;
    x = Math.trunc(x);
    return ((x % 4294967296) + 4294967296) % 4294967296;
}
function enumv(v, list, what) {
    var s = String(v);
    if (list.indexOf(s) < 0) throw TE("The provided value '" + s + "' is not a valid enum value of type " + what + '.');
    return s;
}
function opt(o, what) {
    if (o === undefined || o === null) return {};
    if (!isObj(o)) throw TE(what + ': the options are not an object.');
    return o;
}
function slots(o) { return R.slots(o); }
function ctxOf(c, what) {
    var s = isObj(c) ? R.slots(c) : null;
    if (!s || !s.isContext) throw TE(what + ": parameter 1 is not of type 'BaseAudioContext'.");
    return s;
}

/* ================================================================ AudioBuffer */
function newBuffer(channels, length, rate) {
    var b = R.create('AudioBuffer', {});
    initBuffer(slots(b), channels, length, rate);
    return b;
}
function initBuffer(s, channels, length, rate) {
    if (!(channels >= 1 && channels <= 32)) throw DE('NotSupportedError', 'The number of channels (' + channels + ') is outside [1, 32].');
    if (!(length >= 1)) throw DE('NotSupportedError', 'The length (' + length + ') is not positive.');
    if (!(rate >= 3000 && rate <= 768000)) throw DE('NotSupportedError', 'The sample rate (' + rate + ') is outside [3000, 768000].');
    s.ch = [];
    for (var i = 0; i < channels; i++) s.ch.push(new Float32Array(length));
    s.length = length; s.sampleRate = rate; s.numberOfChannels = channels; s.duration = length / rate;
}
var impl = {};
impl.AudioBuffer = {
    construct: function (self, a, s) {
        var o = a[0];
        if (!isObj(o)) throw TE("Failed to construct 'AudioBuffer': 1 argument required.");
        if (o.length === undefined) throw TE("Failed to construct 'AudioBuffer': required member length is undefined.");
        if (o.sampleRate === undefined) throw TE("Failed to construct 'AudioBuffer': required member sampleRate is undefined.");
        var n = o.numberOfChannels === undefined ? 1 : ulong(o.numberOfChannels);
        initBuffer(s, n, ulong(o.length), fl(o.sampleRate, 'sampleRate'));
    },
    getChannelData: function (self, a, s) {
        var c = ulong(a[0]);
        if (c >= s.ch.length) throw DE('IndexSizeError', 'The channel index ' + c + ' is out of range.');
        return s.ch[c];
    },
    copyFromChannel: function (self, a, s) {
        var dst = a[0], c = ulong(a[1]), off = a[2] === undefined ? 0 : ulong(a[2]);
        if (!(dst instanceof Float32Array)) throw TE("Failed to execute 'copyFromChannel': parameter 1 is not of type 'Float32Array'.");
        if (typeof SharedArrayBuffer === 'function' && dst.buffer instanceof SharedArrayBuffer) throw TE("Failed to execute 'copyFromChannel': The provided Float32Array value must not be shared.");
        if (c >= s.ch.length) throw DE('IndexSizeError', 'The channel index is out of range.');
        var src = s.ch[c];
        if (off >= src.length) return;
        var n = Math.min(dst.length, src.length - off);
        dst.set(src.subarray(off, off + n));
    },
    copyToChannel: function (self, a, s) {
        var src = a[0], c = ulong(a[1]), off = a[2] === undefined ? 0 : ulong(a[2]);
        if (!(src instanceof Float32Array)) throw TE("Failed to execute 'copyToChannel': parameter 1 is not of type 'Float32Array'.");
        if (typeof SharedArrayBuffer === 'function' && src.buffer instanceof SharedArrayBuffer) throw TE("Failed to execute 'copyToChannel': The provided Float32Array value must not be shared.");
        if (c >= s.ch.length) throw DE('IndexSizeError', 'The channel index is out of range.');
        var dst = s.ch[c];
        if (off >= dst.length) return;
        var n = Math.min(src.length, dst.length - off);
        dst.set(src.subarray(0, n), off);
    }
};

/* ================================================================ AudioParam */
function newParam(ctx, node, name, def, min, max, rate, fixed) {
    var p = R.create('AudioParam', {});
    var s = slots(p);
    s.ctx = ctx; s.node = node; s.name = name;
    s.defaultValue = Math.fround(def); s.minValue = Math.fround(min); s.maxValue = Math.fround(max);
    s.automationRate = rate; s.fixedRate = !!fixed;
    s.v = Math.fround(def);     /* ([[current value]]) */
    s.events = [];
    s.inputs = [];              /* (nodes' outputs connected to it) */
    s.isParam = true;
    return p;
}
function clampP(s, v) { return v < s.minValue ? s.minValue : v > s.maxValue ? s.maxValue : v; }
function pTime(v, what) {
    var t = dbl(v, what);
    if (t < 0) throw new RangeError("Failed to execute '" + what + "' on 'AudioParam': The time " + t + ' is negative.');
    return t;
}
/* (a time before the context's current time: that time, as the automation methods clamp it) */
function nowClamp(s, t) {
    var now = 0;
    try { now = +s.ctx.currentTime || 0; } catch (e) { now = 0; }
    return t < now ? now : t;
}
function insertEvent(s, e) {
    /* (a curve overlapping an event, or an event inside a curve: NotSupportedError) */
    for (var i = 0; i < s.events.length; i++) {
        var x = s.events[i];
        if (x.type === 'curve' && e.time > x.time && e.time < x.time + x.duration) throw DE('NotSupportedError', 'The event overlaps a setValueCurveAtTime.');
        if (e.type === 'curve' && x.time > e.time && x.time < e.time + e.duration) throw DE('NotSupportedError', 'setValueCurveAtTime overlaps an event.');
        if (e.type === 'curve' && x.type === 'curve' && x.time === e.time) throw DE('NotSupportedError', 'setValueCurveAtTime overlaps an event.');
    }
    /* (same time and type: replaces; else after the last with that time) */
    var at = s.events.length;
    for (var j = 0; j < s.events.length; j++) {
        var y = s.events[j];
        if (y.time === e.time && y.type === e.type && e.type !== 'curve') { s.events[j] = e; return; }
        if (y.time > e.time) { at = j; break; }
    }
    s.events.splice(at, 0, e);
}
/* the value of an automation timeline at time t (Web Audio 1.6.3), its intrinsic value before any event */
function timelineValue(s, t) {
    var ev = s.events, v = s.base !== undefined ? s.base : s.defaultValue;
    if (!ev.length) return s.v;
    var prevT = 0, prevV = v, i;
    for (i = 0; i < ev.length; i++) {
        var e = ev[i];
        if (e.type === 'linear' || e.type === 'exp') {
            if (t < e.time) {
                if (e.type === 'linear') return prevT >= e.time ? e.value : prevV + (e.value - prevV) * (t - prevT) / (e.time - prevT);
                if (prevV === 0 || prevV * e.value < 0 || prevT >= e.time) return prevV;
                return prevV * Math.pow(e.value / prevV, (t - prevT) / (e.time - prevT));
            }
            prevT = e.time; prevV = e.value;
            continue;
        }
        if (t < e.time) return prevV;
        if (e.type === 'set') { prevT = e.time; prevV = e.value; continue; }
        if (e.type === 'target') {
            var next = ev[i + 1];
            if (!next || t < next.time) return e.tau === 0 ? e.value : e.value + (prevV - e.value) * Math.exp(-(t - e.time) / e.tau);
            if (next.type === 'linear' || next.type === 'exp') { prevT = e.time; continue; }
            prevV = e.tau === 0 ? e.value : e.value + (prevV - e.value) * Math.exp(-(next.time - e.time) / e.tau);
            prevT = next.time;
            continue;
        }
        if (e.type === 'curve') {
            var c = e.curve, N = c.length;
            if (t < e.time + e.duration) {
                var k = (N - 1) / e.duration * (t - e.time), k0 = Math.floor(k);
                if (k0 >= N - 1) return c[N - 1];
                return c[k0] + (c[k0 + 1] - c[k0]) * (k - k0);
            }
            prevT = e.time + e.duration; prevV = c[N - 1];
            continue;
        }
    }
    return prevV;
}
function paramChecks(self) { var s = slots(self); if (!s || !s.isParam) throw TE('Illegal invocation'); return s; }
function nowOf(s) { return s.ctx.frame / s.ctx.sampleRate; }
impl.AudioParam = {
    /* (read back within its nominal range, as engines clip it) */
    get_value: function (self, s) { return clampP(s, s.v); },
    set_value: function (self, v, s) {
        var x = fl(v, 'value');
        s.v = x;
        /* (setValueAtTime(value, currentTime), Web Audio 1.6.2) */
        var t = nowOf(s);
        if (!s.events.length) s.base = x;
        else insertEvent(s, { type: 'set', time: t, value: x });
    },
    set_automationRate: function (self, v, s) {
        var r = String(v);
        if (r !== 'a-rate' && r !== 'k-rate') return;
        if (s.fixedRate && r !== s.automationRate) throw DE('InvalidStateError', 'The automation rate of ' + s.name + ' cannot be changed.');
        s.automationRate = r;
    },
    setValueAtTime: function (self, a, s) {
        var v = fl(a[0], 'value'), t = pTime(a[1], 'setValueAtTime');
        insertEvent(s, { type: 'set', time: nowClamp(s, Math.max(t, 0)), value: v });
        return self;
    },
    linearRampToValueAtTime: function (self, a, s) {
        var v = fl(a[0], 'value'), t = pTime(a[1], 'linearRampToValueAtTime');
        insertEvent(s, { type: 'linear', time: nowClamp(s, t), value: v });
        return self;
    },
    exponentialRampToValueAtTime: function (self, a, s) {
        var v = fl(a[0], 'value');
        if (v === 0) throw new RangeError("Failed to execute 'exponentialRampToValueAtTime' on 'AudioParam': The float target value provided (0) should not be in the range (-1.40130e-45, 1.40130e-45).");
        var t = pTime(a[1], 'exponentialRampToValueAtTime');
        insertEvent(s, { type: 'exp', time: nowClamp(s, t), value: v });
        return self;
    },
    setTargetAtTime: function (self, a, s) {
        var v = fl(a[0], 'target'), t = pTime(a[1], 'setTargetAtTime'), tau = fl(a[2], 'timeConstant');
        if (tau < 0) throw new RangeError("Failed to execute 'setTargetAtTime' on 'AudioParam': The timeConstant is negative.");
        insertEvent(s, { type: 'target', time: nowClamp(s, t), value: v, tau: tau });
        return self;
    },
    setValueCurveAtTime: function (self, a, s) {
        var src = a[0];
        if (!isObj(src) || typeof src[Symbol.iterator] !== 'function') throw TE("Failed to execute 'setValueCurveAtTime': The values are not a sequence.");
        var curve = Float32Array.from(Array.from(src).map(function (x) { return fl(x, 'curve value'); }));
        var t = pTime(a[1], 'setValueCurveAtTime'), d = dbl(a[2], 'duration');
        if (!(d > 0)) throw new RangeError("Failed to execute 'setValueCurveAtTime' on 'AudioParam': The duration is not positive.");
        if (curve.length < 2) throw DE('InvalidStateError', 'The curve has fewer than 2 values.');
        insertEvent(s, { type: 'curve', time: nowClamp(s, t), duration: d, curve: curve });
        return self;
    },
    cancelScheduledValues: function (self, a, s) {
        var t = pTime(a[0], 'cancelScheduledValues');
        s.events = s.events.filter(function (e) { return e.time < t && !(e.type === 'curve' && e.time + e.duration > t); });
        return self;
    },
    cancelAndHoldAtTime: function (self, a, s) {
        var t = pTime(a[0], 'cancelAndHoldAtTime');
        var v = timelineValue(s, t);
        var keep = [];
        s.events.forEach(function (e) {
            if (e.type === 'curve' && e.time <= t && e.time + e.duration > t) {
                /* (a curve going: cut at t) */
                var n = Math.max(2, Math.ceil(e.curve.length * (t - e.time) / e.duration) + 1);
                var c = new Float32Array(n);
                for (var i = 0; i < n; i++) c[i] = timelineValue({ events: [e], defaultValue: 0, v: 0 }, e.time + (t - e.time) * i / (n - 1));
                if (t > e.time) keep.push({ type: 'curve', time: e.time, duration: t - e.time, curve: c });
                return;
            }
            if (e.time <= t) keep.push(e);
            else if (e.type === 'linear' || e.type === 'exp') { if (!keep.held) { keep.push({ type: e.type, time: t, value: v }); keep.held = true; } }
        });
        if (!keep.held) keep.push({ type: 'set', time: t, value: v });
        delete keep.held;
        s.events = keep;
        return self;
    }
};
impl.AudioPlaybackStats = {
    get_totalDuration: function (self, s) { return s.ctx.frame / s.ctx.sampleRate; },
    get_underrunDuration: function () { return 0; }, get_underrunEvents: function () { return 0; },
    get_averageLatency: function () { return 0; }, get_minimumLatency: function () { return 0; }, get_maximumLatency: function () { return 0; },
    resetLatency: function () { return undefined; },
    toJSON: function (self, a, s) { return { underrunDuration: 0, underrunEvents: 0, totalDuration: s.ctx.frame / s.ctx.sampleRate, averageLatency: 0, minimumLatency: 0, maximumLatency: 0 }; }
};
/* this quantum's values of a param: an array (a-rate) or its one value (k-rate) */
function paramValues(ps, n) {
    var ctx = ps.ctx, sr = ctx.sampleRate, f0 = ctx.frame;
    var inputs = ps.inputs.length ? mixInputs(ps.inputs, 1, 'speakers', 'max', 1)[0] : null;
    var simple = !ps.events.length && !inputs;
    /* (ps.v: the intrinsic value, the timeline's; an input adds to the computed value only, Web Audio "computedValue") */
    if (ps.automationRate === 'k-rate' || simple) {
        var tv = timelineValue(ps, f0 / sr), v = tv;
        if (inputs) v += inputs[0];
        v = clampP(ps, Math.fround(v));
        ps.v = inputs ? clampP(ps, Math.fround(tv)) : v;
        if (ps.automationRate === 'k-rate' || simple) return v;
    }
    var out = new Float32Array(n), t0v = null;
    for (var i = 0; i < n; i++) {
        var x = timelineValue(ps, (f0 + i) / sr);
        if (i === 0) t0v = x;
        if (inputs) x += inputs[i];
        out[i] = clampP(ps, x);
    }
    ps.v = inputs ? clampP(ps, t0v) : out[0];
    return out;
}
function pv(vals, i) { return typeof vals === 'number' ? vals : vals[i]; }

/* ================================================================ contexts */
var contexts = [];
function makeContext(self, s, channels, rate, length, offline) {
    s.isContext = true; s.sampleRate = rate; s.frame = 0; s.offline = offline; s.length = length || 0;
    s.state = 'suspended'; s.nodes = []; s.renderQuantumSize = Q;
    s.channels = channels;
    s.self = self;
    s.dest = R.create('AudioDestinationNode', {});
    initNode(s.dest, s, { inputs: 1, outputs: 0, channelCount: channels, mode: 'explicit', interp: 'speakers', kind: 'destination' });
    slots(s.dest).maxChannelCount = offline ? channels : 2;
    s.listener = R.create('AudioListener', { ctx: s });
    var ls = slots(s.listener);
    ['positionX', 'positionY', 'positionZ'].forEach(function (k) { ls[k] = newParam(s, null, k, 0, -FLT_MAX, FLT_MAX, 'a-rate'); });
    ls.forwardX = newParam(s, null, 'forwardX', 0, -FLT_MAX, FLT_MAX, 'a-rate');
    ls.forwardY = newParam(s, null, 'forwardY', 0, -FLT_MAX, FLT_MAX, 'a-rate');
    ls.forwardZ = newParam(s, null, 'forwardZ', -1, -FLT_MAX, FLT_MAX, 'a-rate');
    ls.upX = newParam(s, null, 'upX', 0, -FLT_MAX, FLT_MAX, 'a-rate');
    ls.upY = newParam(s, null, 'upY', 1, -FLT_MAX, FLT_MAX, 'a-rate');
    ls.upZ = newParam(s, null, 'upZ', 0, -FLT_MAX, FLT_MAX, 'a-rate');
    s.worklet = R.create('AudioWorklet', { ctx: s });
    s.processors = Object.create(null);
    contexts.push(s);
}
function setState(s, st) {
    if (s.state === st) return;
    s.state = st;
    global.setTimeout(function () { try { s.self.dispatchEvent(new global.Event('statechange')); } catch (e) { } }, 0);
}
var baseCtx = {
    get_sampleRate: function (self, s) { return s.sampleRate; },
    get_currentTime: function (self, s) { return s.frame / s.sampleRate; },
    get_destination: function (self, s) { return s.dest; },
    get_listener: function (self, s) { return s.listener; },
    get_state: function (self, s) { return s.state; },
    get_renderQuantumSize: function (self, s) { return s.rqHint || Q; },
    get_audioWorklet: function (self, s) { return s.worklet; },
    createBuffer: function (self, a, s) { return newBuffer(ulong(a[0]), ulong(a[1]), fl(a[2], 'sampleRate')); },
    decodeAudioData: function (self, a, s) {
        var data = a[0], ok = a[1], bad = a[2];
        var fail = function (e) {
            if (typeof bad === 'function') global.setTimeout(function () { bad.call(undefined, e); }, 0);
            return Promise.reject(e);
        };
        if (!(data instanceof ArrayBuffer)) return fail(TE("Failed to execute 'decodeAudioData': parameter 1 is not of type 'ArrayBuffer'."));
        if (data.detached || data.byteLength === 0 && data.__detached) return fail(DE('DataCloneError', 'The buffer is detached.'));
        var bytes;
        try { bytes = new Uint8Array(data.slice(0)); if (typeof data.transfer === 'function') data.transfer(); } catch (e) { return fail(DE('DataCloneError', 'The buffer is detached.')); }
        return new Promise(function (resolve, reject) {
            global.setTimeout(function () {
                var buf = decodeWav(bytes, s.sampleRate);
                if (!buf) {
                    var e = DE('EncodingError', 'Unable to decode audio data.');
                    if (typeof bad === 'function') try { bad.call(undefined, e); } catch (x) { }
                    reject(e);
                    return;
                }
                if (typeof ok === 'function') try { ok.call(undefined, buf); } catch (x) { }
                resolve(buf);
            }, 0);
        });
    },
    createBufferSource: function (self) { return new global.AudioBufferSourceNode(self); },
    createConstantSource: function (self) { return new global.ConstantSourceNode(self); },
    createGain: function (self) { return new global.GainNode(self); },
    createDelay: function (self, a) { return new global.DelayNode(self, a.length && a[0] !== undefined ? { maxDelayTime: a[0] } : {}); },
    createBiquadFilter: function (self) { return new global.BiquadFilterNode(self); },
    createIIRFilter: function (self, a) { return new global.IIRFilterNode(self, { feedforward: a[0], feedback: a[1] }); },
    createWaveShaper: function (self) { return new global.WaveShaperNode(self); },
    createPanner: function (self) { return new global.PannerNode(self); },
    createStereoPanner: function (self) { return new global.StereoPannerNode(self); },
    createConvolver: function (self) { return new global.ConvolverNode(self); },
    createDynamicsCompressor: function (self) { return new global.DynamicsCompressorNode(self); },
    createAnalyser: function (self) { return new global.AnalyserNode(self); },
    createOscillator: function (self) { return new global.OscillatorNode(self); },
    createChannelSplitter: function (self, a) { return new global.ChannelSplitterNode(self, { numberOfOutputs: a[0] === undefined ? 6 : a[0] }); },
    createChannelMerger: function (self, a) { return new global.ChannelMergerNode(self, { numberOfInputs: a[0] === undefined ? 6 : a[0] }); },
    createPeriodicWave: function (self, a) {
        var c = a[2] || {};
        return new global.PeriodicWave(self, { real: a[0], imag: a[1], disableNormalization: !!c.disableNormalization });
    },
    createScriptProcessor: function (self, a, s) {
        var bs = a[0] === undefined ? 0 : ulong(a[0]), ni = a[1] === undefined ? 2 : ulong(a[1]), no = a[2] === undefined ? 2 : ulong(a[2]);
        if ([0, 256, 512, 1024, 2048, 4096, 8192, 16384].indexOf(bs) < 0) throw DE('IndexSizeError', 'The buffer size ' + bs + ' is not a power of two in [256, 16384].');
        if (ni > 32 || no > 32) throw DE('IndexSizeError', 'The number of channels is more than 32.');
        if (ni === 0 && no === 0) throw DE('IndexSizeError', 'The numbers of input and output channels are both zero.');
        var n = R.create('ScriptProcessorNode', {});
        initNode(n, s, { inputs: 1, outputs: 1, channelCount: ni || 1, mode: 'explicit', interp: 'speakers', kind: 'script' });
        var ns = slots(n);
        ns.bufferSize = bs || 1024; ns.inCh = ni; ns.outCh = no; ns.fixedCount = true;
        ns.inBuf = []; ns.outQueue = null; ns.pos = 0;
        return n;
    },
    createMediaElementSource: function (self, a) { return new global.MediaElementAudioSourceNode(self, { mediaElement: a[0] }); },
    createMediaStreamDestination: function (self) { return new global.MediaStreamAudioDestinationNode(self); }
};
impl.BaseAudioContext = baseCtx;
function mergeImpl(name, extra) { var o = {}; Object.keys(baseCtx).forEach(function (k) { o[k] = baseCtx[k]; }); Object.keys(extra).forEach(function (k) { o[k] = extra[k]; }); impl[name] = o; }
/* (AudioContextOptions / OfflineAudioContextOptions renderSizeHint: "default" and "hardware" the usual quantum, a number
 * that quantum's size, within 1 .. 6 s of frames; rendering itself goes by 128 frames here) */
function renderHint(o, rate) {
    var h = o.renderSizeHint;
    if (h === undefined || h === 'default' || h === 'hardware') return Q;
    if (typeof h === 'string') { enumv(h, ['default', 'hardware'], 'AudioContextRenderSizeCategory'); return Q; }
    var n = Number(h);
    if (!isFinite(n)) throw TE("The provided value is non-finite.");
    n = Math.trunc(n);
    var max = Math.floor(6 * rate);
    if (n < 1 || n > max) throw DE('NotSupportedError', 'The render size hint ' + n + ' is outside [1, ' + max + '].');
    return n;
}
mergeImpl('AudioContext', {
    construct: function (self, a, s) {
        /* (a document not fully active, one with no browsing context: none made) */
        if ((global.document && !global.document.defaultView) || global[Symbol.for('cyber.inactive')]) throw new global.DOMException("Failed to construct 'AudioContext': The document is not fully active.", 'InvalidStateError');
        var o = opt(a[0], "Failed to construct 'AudioContext'");
        var rate = o.sampleRate === undefined ? 48000 : fl(o.sampleRate, 'sampleRate');
        if (!(rate >= 3000 && rate <= 768000)) throw DE('NotSupportedError', 'The sample rate ' + rate + ' is outside [3000, 768000].');
        if (o.latencyHint !== undefined && typeof o.latencyHint !== 'number') enumv(o.latencyHint, ['balanced', 'interactive', 'playback'], 'AudioContextLatencyCategory');
        var rq = renderHint(o, rate);
        makeContext(self, s, 2, rate, 0, false);
        s.rqHint = rq;
        s.baseLatency = rq / rate; s.outputLatency = 0; s.sinkId = '';
        s.started = Date.now();
        /* (running once it may: no autoplay policy here) */
        global.setTimeout(function () { if (s.state === 'suspended' && !s.userSuspended && !s.closed) { setState(s, 'running'); startRealtime(s); } }, 0);
    },
    get_baseLatency: function (self, s) { return s.baseLatency; },
    /* (its playback statistics: how much it has played, in seconds; no underruns, no latency measured here) */
    get_playbackStats: function (self, s) { return s.pbStats || (s.pbStats = R.create('AudioPlaybackStats', { ctx: s })); },
    get_outputLatency: function (self, s) { return s.outputLatency; },
    get_sinkId: function (self, s) { return s.sinkId; },
    getOutputTimestamp: function (self, a, s) { return { contextTime: s.frame / s.sampleRate, performanceTime: global.performance ? global.performance.now() : 0 }; },
    resume: function (self, a, s) {
        if (s.closed) return Promise.reject(DE('InvalidStateError', 'The context is closed.'));
        s.userSuspended = false;
        return new Promise(function (r) { global.setTimeout(function () { setState(s, 'running'); startRealtime(s); r(); }, 0); });
    },
    suspend: function (self, a, s) {
        if (s.closed) return Promise.reject(DE('InvalidStateError', 'The context is closed.'));
        s.userSuspended = true;
        return new Promise(function (r) { global.setTimeout(function () { setState(s, 'suspended'); r(); }, 0); });
    },
    close: function (self, a, s) {
        if (s.closed) return Promise.reject(DE('InvalidStateError', 'The context is already closed.'));
        s.closed = true;
        return new Promise(function (r) { global.setTimeout(function () { setState(s, 'closed'); r(); }, 0); });
    },
    setSinkId: function (self, a, s) { s.sinkId = isObj(a[0]) ? a[0] : String(a[0]); return Promise.resolve(); },
    createMediaStreamSource: function (self, a) { return new global.MediaStreamAudioSourceNode(self, { mediaStream: a[0] }); },
    createMediaStreamTrackSource: function (self, a) { return new global.MediaStreamTrackAudioSourceNode(self, { mediaStreamTrack: a[0] }); }
});
mergeImpl('OfflineAudioContext', {
    construct: function (self, a, s) {
        var ch, len, rate;
        if (isObj(a[0])) {
            var o = a[0];
            if (o.length === undefined) throw TE("Failed to construct 'OfflineAudioContext': required member length is undefined.");
            if (o.sampleRate === undefined) throw TE("Failed to construct 'OfflineAudioContext': required member sampleRate is undefined.");
            ch = o.numberOfChannels === undefined ? 1 : ulong(o.numberOfChannels); len = ulong(o.length); rate = fl(o.sampleRate, 'sampleRate');
        } else {
            if (a.length < 3) throw TE("Failed to construct 'OfflineAudioContext': 3 arguments required, but only " + a.length + ' present.');
            ch = ulong(a[0]); len = ulong(a[1]); rate = fl(a[2], 'sampleRate');
        }
        if (!(ch >= 1 && ch <= 32)) throw DE('NotSupportedError', 'The number of channels ' + ch + ' is outside [1, 32].');
        if (!(len >= 1)) throw DE('NotSupportedError', 'The length ' + len + ' is not positive.');
        if (!(rate >= 3000 && rate <= 768000)) throw DE('NotSupportedError', 'The sample rate ' + rate + ' is outside [3000, 768000].');
        var rq = isObj(a[0]) ? renderHint(a[0], rate) : Q;
        makeContext(self, s, ch, rate, len, true);
        s.rqHint = rq;
        s.suspends = [];
    },
    get_length: function (self, s) { return s.length; },
    startRendering: function (self, a, s) {
        if (s.renderStarted) return Promise.reject(DE('InvalidStateError', 'The rendering has already started.'));
        s.renderStarted = true;
        s.out = newBuffer(s.channels, s.length, s.sampleRate);
        return new Promise(function (resolve, reject) {
            s.done = resolve;
            setState(s, 'running');
            global.setTimeout(function () { renderOffline(s); }, 0);
        });
    },
    resume: function (self, a, s) {
        if (!s.renderStarted) return Promise.reject(DE('InvalidStateError', 'The rendering has not started.'));
        if (s.state === 'closed') return Promise.reject(DE('InvalidStateError', 'The context is closed.'));
        if (s.state === 'running') return Promise.resolve();
        return new Promise(function (r) {
            global.setTimeout(function () { setState(s, 'running'); r(); renderOffline(s); }, 0);
        });
    },
    suspend: function (self, a, s) {
        var t = dbl(a[0], 'suspendTime');
        if (t < 0) return Promise.reject(DE('InvalidStateError', 'The suspend time is negative.'));
        var frame = Math.floor(t * s.sampleRate / Q) * Q;
        if (frame >= s.length) return Promise.reject(DE('InvalidStateError', 'The suspend time is past the length.'));
        if (s.renderStarted && frame <= s.frame) return Promise.reject(DE('InvalidStateError', 'The suspend time is not in the future.'));
        if (s.suspends.some(function (x) { return x.frame === frame; })) return Promise.reject(DE('InvalidStateError', 'A suspend is already scheduled at that time.'));
        return new Promise(function (r) { s.suspends.push({ frame: frame, resolve: r }); });
    }
});
function renderOffline(s) {
    var budget = 512;     /* (quanta per task: suspend and the event loop get their turns) */
    while (s.frame < s.length && s.state === 'running') {
        var sus = null;
        for (var i = 0; i < s.suspends.length; i++) if (s.suspends[i].frame === s.frame) { sus = s.suspends[i]; s.suspends.splice(i, 1); break; }
        if (sus) {
            s.state = 'suspended';
            try { s.self.dispatchEvent(new global.Event('statechange')); } catch (e) { }
            sus.resolve();
            return;
        }
        if (budget-- <= 0) { global.setTimeout(function () { renderOffline(s); }, 0); return; }
        renderQuantum(s, Math.min(Q, s.length - s.frame), s.out);
    }
    if (s.frame >= s.length && s.state !== 'closed') {
        setState(s, 'closed');
        var buf = s.out;
        global.setTimeout(function () {
            try {
                var E = global.OfflineAudioCompletionEvent;
                s.self.dispatchEvent(new E('complete', { renderedBuffer: buf }));
            } catch (e) { }
            s.done(buf);
        }, 0);
    }
}
/* (a realtime context: rendered nowhere, as wall time passes) */
function startRealtime(s) {
    if (s.timer || s.offline) return;
    var last = Date.now();
    s.timer = global.setInterval(function () {
        if (s.state !== 'running') { if (s.state === 'closed') { global.clearInterval(s.timer); s.timer = null; } last = Date.now(); return; }
        var now = Date.now(), want = Math.floor((now - last) / 1000 * s.sampleRate / Q);
        if (want <= 0) return;
        last += want * Q / s.sampleRate * 1000;
        if (want > 400) want = 400;
        /* (nothing that needs samples: only time passes, and sources end when they would) */
        if (!s.nodes.some(function (n) { return n.kind === 'script' || n.kind === 'analyser' || n.kind === 'worklet' || n.kind === 'msdest'; })) {
            s.frame += want * Q;
            var now = s.frame / s.sampleRate;
            s.nodes.forEach(function (n) {
                if (n.startTime === undefined || n.startTime < 0 || n.ended) return;
                var end = n.stopTime;
                if (n.kind === 'buffersource' && n.buf && !n.loop) end = Math.min(end, n.startTime + (R.slots(n.buf).duration - (n.offset || 0)));
                if (now >= end) endSource(n);
            });
            if (s.pendingEnded && s.pendingEnded.length) {
                var l = s.pendingEnded; s.pendingEnded = [];
                l.forEach(function (node) { global.setTimeout(function () { try { node.dispatchEvent(new global.Event('ended')); } catch (e) { } }, 0); });
            }
            return;
        }
        for (var i = 0; i < want; i++) renderQuantum(s, Q, null);
    }, 20);
}

/* ================================================================ nodes */
function initNode(node, ctx, d) {
    var s = slots(node);
    s.ctx = ctx; s.isNode = true; s.kind = d.kind;
    s.numberOfInputs = d.inputs; s.numberOfOutputs = d.outputs;
    s.channelCount = d.channelCount; s.channelCountMode = d.mode; s.channelInterpretation = d.interp;
    s.ins = []; for (var i = 0; i < d.inputs; i++) s.ins.push([]);
    s.outs = [];          /* (where its outputs go: { output, node, input } or { output, param }) */
    s.memo = -1; s.result = null;
    s.self = node;
    ctx.nodes.push(s);
    return s;
}
function applyNodeOptions(s, o, what) {
    if (o.channelCount !== undefined) setChannelCount(s, o.channelCount, what);
    if (o.channelCountMode !== undefined) setChannelCountMode(s, enumv(o.channelCountMode, ['max', 'clamped-max', 'explicit'], 'ChannelCountMode'), true);
    if (o.channelInterpretation !== undefined) setChannelInterp(s, enumv(o.channelInterpretation, ['speakers', 'discrete'], 'ChannelInterpretation'), true);
}
function setChannelCount(s, v, what) {
    var n = ulong(v);
    if (s.kind === 'destination') {
        if (n === 0 || n > s.maxChannelCount) throw DE('IndexSizeError', 'The channel count ' + n + ' is outside [1, ' + s.maxChannelCount + '].');
        if (s.ctx.offline && n !== s.channelCount) throw DE('InvalidStateError', "An OfflineAudioContext's destination channel count cannot be changed.");
    }
    if (n === 0 || n > 32) throw DE('NotSupportedError', 'The channel count ' + n + ' is outside [1, 32].');
    if (s.fixedCount && n !== s.channelCount) throw DE(s.kind === 'script' || s.kind === 'merger' || s.kind === 'splitter' ? (s.kind === 'script' ? 'NotSupportedError' : 'InvalidStateError') : 'NotSupportedError', 'The channel count of this node cannot be changed.');
    if (s.maxCount && n > s.maxCount) throw DE('NotSupportedError', 'The channel count ' + n + ' is more than ' + s.maxCount + '.');
    s.channelCount = n;
}
function setChannelCountMode(s, m, strict) {
    if (s.fixedMode && m !== s.channelCountMode) throw DE(s.kind === 'script' ? 'NotSupportedError' : s.kind === 'splitter' || s.kind === 'merger' ? 'InvalidStateError' : 'NotSupportedError', 'The channel count mode of this node cannot be changed.');
    if (s.noMax && m === 'max') throw DE('NotSupportedError', "The channel count mode cannot be 'max'.");
    if (s.kind === 'destination' && s.ctx.offline && m !== s.channelCountMode) throw DE('InvalidStateError', "An OfflineAudioContext's destination channel count mode cannot be changed.");
    s.channelCountMode = m;
}
function setChannelInterp(s, m) {
    if (s.fixedInterp && m !== s.channelInterpretation) throw DE('InvalidStateError', 'The channel interpretation of this node cannot be changed.');
    s.channelInterpretation = m;
}
impl.AudioNode = {
    get_context: function (self, s) { return s.ctx.self; },
    get_numberOfInputs: function (self, s) { return s.numberOfInputs; },
    get_numberOfOutputs: function (self, s) { return s.numberOfOutputs; },
    get_channelCount: function (self, s) { return s.channelCount; },
    set_channelCount: function (self, v, s) { setChannelCount(s, v, 'channelCount'); },
    get_channelCountMode: function (self, s) { return s.channelCountMode; },
    set_channelCountMode: function (self, v, s) {
        var m = String(v);
        if (['max', 'clamped-max', 'explicit'].indexOf(m) < 0) return;
        setChannelCountMode(s, m);
    },
    get_channelInterpretation: function (self, s) { return s.channelInterpretation; },
    set_channelInterpretation: function (self, v, s) {
        var m = String(v);
        if (['speakers', 'discrete'].indexOf(m) < 0) return;
        setChannelInterp(s, m);
    },
    connect: function (self, a, s) {
        var dst = a[0], output = a[1] === undefined ? 0 : ulong(a[1]);
        var ds = isObj(dst) ? R.slots(dst) : null;
        if (!ds || (!ds.isNode && !ds.isParam)) throw TE("Failed to execute 'connect' on 'AudioNode': parameter 1 is not of type 'AudioNode' or 'AudioParam'.");
        if (ds.ctx !== s.ctx) throw DE('InvalidAccessError', 'The destination belongs to another context.');
        if (output >= s.numberOfOutputs) throw DE('IndexSizeError', 'The output index ' + output + ' is out of range.');
        if (ds.isParam) {
            if (!ds.inputs.some(function (c) { return c.node === s && c.output === output; })) ds.inputs.push({ node: s, output: output });
            if (!s.outs.some(function (c) { return c.param === ds && c.output === output; })) s.outs.push({ output: output, param: ds });
            return undefined;
        }
        var input = a[2] === undefined ? 0 : ulong(a[2]);
        if (input >= ds.numberOfInputs) throw DE('IndexSizeError', 'The input index ' + input + ' is out of range.');
        if (!ds.ins[input].some(function (c) { return c.node === s && c.output === output; })) ds.ins[input].push({ node: s, output: output });
        if (!s.outs.some(function (c) { return c.node === ds && c.output === output && c.input === input; })) s.outs.push({ output: output, node: ds, input: input });
        return dst;
    },
    disconnect: function (self, a, s) {
        var drop = function (c) {
            if (c.param) c.param.inputs = c.param.inputs.filter(function (x) { return !(x.node === s && x.output === c.output); });
            else c.node.ins[c.input] = c.node.ins[c.input].filter(function (x) { return !(x.node === s && x.output === c.output); });
        };
        var keep = [];
        if (a.length === 0) { s.outs.forEach(drop); s.outs = []; return; }
        if (typeof a[0] === 'number' || !isObj(a[0])) {
            var o = ulong(a[0]);
            if (o >= s.numberOfOutputs) throw DE('IndexSizeError', 'The output index ' + o + ' is out of range.');
            s.outs.forEach(function (c) { if (c.output === o) drop(c); else keep.push(c); });
            s.outs = keep;
            return;
        }
        var ds = R.slots(a[0]);
        if (!ds || (!ds.isNode && !ds.isParam)) throw TE("Failed to execute 'disconnect' on 'AudioNode': parameter 1 is not of type 'AudioNode' or 'AudioParam'.");
        var out = a.length > 1 ? ulong(a[1]) : -1, inp = a.length > 2 ? ulong(a[2]) : -1;
        if (out >= 0 && out >= s.numberOfOutputs) throw DE('IndexSizeError', 'The output index ' + out + ' is out of range.');
        if (inp >= 0 && ds.isNode && inp >= ds.numberOfInputs) throw DE('IndexSizeError', 'The input index ' + inp + ' is out of range.');
        var found = false;
        s.outs.forEach(function (c) {
            var hit = (ds.isParam ? c.param === ds : c.node === ds) && (out < 0 || c.output === out) && (inp < 0 || c.input === inp);
            if (hit) { found = true; drop(c); } else keep.push(c);
        });
        if (!found) throw DE('InvalidAccessError', 'The node is not connected to the destination given.');
        s.outs = keep;
    }
};

/* ---- channel mixing (Web Audio 4.6) ---- */
var R2 = Math.SQRT1_2;
function mixTo(bus, n, interp) {
    var m = bus.length;
    if (m === n) return bus;
    var len = bus[0].length, out = [], i;
    for (i = 0; i < n; i++) out.push(new Float32Array(len));
    if (interp === 'speakers' && (m === 1 || m === 2 || m === 4 || m === 6) && (n === 1 || n === 2 || n === 4 || n === 6)) {
        var L = bus[0], Rr = bus[1], C, SL, SR, LFE;
        for (i = 0; i < len; i++) {
            if (m === 1) {
                if (n === 2) { out[0][i] = L[i]; out[1][i] = L[i]; }
                else if (n === 4) { out[0][i] = L[i]; out[1][i] = L[i]; }
                else if (n === 6) out[2][i] = L[i];
            } else if (m === 2) {
                if (n === 1) out[0][i] = 0.5 * (L[i] + Rr[i]);
                else { out[0][i] = L[i]; out[1][i] = Rr[i]; }
            } else if (m === 4) {
                SL = bus[2]; SR = bus[3];
                if (n === 1) out[0][i] = 0.25 * (L[i] + Rr[i] + SL[i] + SR[i]);
                else if (n === 2) { out[0][i] = 0.5 * (L[i] + SL[i]); out[1][i] = 0.5 * (Rr[i] + SR[i]); }
                else if (n === 6) { out[0][i] = L[i]; out[1][i] = Rr[i]; out[4][i] = SL[i]; out[5][i] = SR[i]; }
            } else if (m === 6) {
                C = bus[2]; LFE = bus[3]; SL = bus[4]; SR = bus[5];
                if (n === 1) out[0][i] = R2 * (L[i] + Rr[i]) + C[i] + 0.5 * (SL[i] + SR[i]);
                else if (n === 2) { out[0][i] = L[i] + R2 * (C[i] + SL[i]); out[1][i] = Rr[i] + R2 * (C[i] + SR[i]); }
                else if (n === 4) { out[0][i] = L[i] + R2 * C[i]; out[1][i] = Rr[i] + R2 * C[i]; out[2][i] = SL[i]; out[3][i] = SR[i]; }
                void LFE;
            }
        }
        return out;
    }
    for (i = 0; i < Math.min(m, n); i++) out[i].set(bus[i]);
    return out;
}
function computedChannels(s, conns) {
    var max = 0;
    conns.forEach(function (c) { var b = outputOf(c.node, c.output); if (b && b.length > max) max = b.length; });
    if (s.channelCountMode === 'explicit') return s.channelCount;
    if (!max) return s.channelCountMode === 'explicit' ? s.channelCount : 1;
    if (s.channelCountMode === 'clamped-max') return Math.min(max, s.channelCount);
    return max;
}
/* (an input's connections summed, mixed to n channels) */
function mixInputs(conns, n, interp, mode, count) {
    var out = [], i;
    for (i = 0; i < n; i++) out.push(new Float32Array(Q));
    conns.forEach(function (c) {
        var b = outputOf(c.node, c.output);
        if (!b) return;
        var m = mixTo(b, n, interp);
        for (var k = 0; k < n; k++) { var o = out[k], x = m[k]; for (var j = 0; j < Q; j++) o[j] += x[j]; }
    });
    void mode; void count;
    return out;
}
function inputBus(s, idx) {
    var conns = s.ins[idx] || [];
    var n = computedChannels(s, conns);
    var silent = !conns.some(function (c) { return outputOf(c.node, c.output); });
    var b = mixInputs(conns, n, s.channelInterpretation);
    b.silent = silent;
    return b;
}
function silence(n) { var o = []; for (var i = 0; i < n; i++) o.push(new Float32Array(Q)); return o; }
/* a node's output this quantum (memoized; a cycle without a delay is silent) */
function outputOf(s, output) {
    var ctx = s.ctx;
    if (s.memo === ctx.frame) return s.result ? s.result[output] : null;
    if (s.busy) {
        if (s.kind === 'delay') return s.delayEarly ? s.delayEarly() : null;
        return null;
    }
    s.busy = true;
    var r;
    try { r = s.process ? s.process(s) : null; }
    finally { s.busy = false; }
    s.memo = ctx.frame;
    s.result = r;
    return r ? r[output] : null;
}
function renderQuantum(ctx, n, outBuf) {
    var ds = slots(ctx.dest);
    var bus = inputBus(ds, 0);
    var b = mixTo(bus, ctx.channels, ds.channelInterpretation);
    /* (the nodes nothing pulls still run: sources' ended events, script processors, worklets, analysers) */
    ctx.nodes.forEach(function (s) { if (s.alwaysRun && s.memo !== ctx.frame) outputOf(s, 0); });
    if (outBuf) {
        var os = slots(outBuf);
        for (var c = 0; c < ctx.channels; c++) os.ch[c].set(n < Q ? b[c].subarray(0, n) : b[c], ctx.frame);
    }
    ctx.frame += Q;
    if (ctx.pendingEnded && ctx.pendingEnded.length) {
        var l = ctx.pendingEnded; ctx.pendingEnded = [];
        l.forEach(function (node) { global.setTimeout(function () { try { node.dispatchEvent(new global.Event('ended')); } catch (e) { } }, 0); });
    }
}
impl.AudioDestinationNode = { get_maxChannelCount: function (self, s) { return s.maxChannelCount; } };
impl.AudioListener = {};
['positionX', 'positionY', 'positionZ', 'forwardX', 'forwardY', 'forwardZ', 'upX', 'upY', 'upZ'].forEach(function (k) {
    impl.AudioListener['get_' + k] = function (self, s) { return s[k]; };
});
impl.AudioListener.setPosition = function (self, a, s) { s.positionX.value = a[0]; s.positionY.value = a[1]; s.positionZ.value = a[2]; };
impl.AudioListener.setOrientation = function (self, a, s) { s.forwardX.value = a[0]; s.forwardY.value = a[1]; s.forwardZ.value = a[2]; s.upX.value = a[3]; s.upY.value = a[4]; s.upZ.value = a[5]; };

/* ---- scheduled sources ---- */
function scheduled(s) {
    s.startTime = -1; s.stopTime = Infinity; s.ended = false; s.alwaysRun = true;
}
impl.AudioScheduledSourceNode = {
    start: function (self, a, s) {
        if (s.startTime >= 0) throw DE('InvalidStateError', 'start() has already been called.');
        var t = a[0] === undefined ? 0 : dbl(a[0], 'when');
        if (t < 0) throw new RangeError("Failed to execute 'start': The start time is negative.");
        if (s.kind === 'buffersource') {
            var off = a[1] === undefined ? 0 : dbl(a[1], 'offset');
            if (off < 0) throw new RangeError("Failed to execute 'start': The offset is negative.");
            var dur = a[2] === undefined ? Infinity : dbl(a[2], 'duration');
            if (dur < 0) throw new RangeError("Failed to execute 'start': The duration is negative.");
            s.offset = off; s.duration = dur;
        }
        s.startTime = t;
    },
    stop: function (self, a, s) {
        if (s.startTime < 0) throw DE('InvalidStateError', 'stop() before start().');
        var t = a[0] === undefined ? 0 : dbl(a[0], 'when');
        if (t < 0) throw new RangeError("Failed to execute 'stop': The stop time is negative.");
        s.stopTime = t;
    }
};
/* (this quantum's frames a source plays: [from, to) indices, or null) */
function playRange(s) {
    var ctx = s.ctx, sr = ctx.sampleRate, f0 = ctx.frame;
    if (s.ended || s.startTime < 0) return null;
    var startF = s.startTime * sr, stopF = s.stopTime * sr;
    var a = Math.max(0, Math.ceil(startF - f0)), b = Math.min(Q, Math.ceil(stopF - f0));
    if (stopF <= f0 || (stopF <= startF && f0 >= startF)) { endSource(s); return null; }
    if (a >= Q) return null;
    if (b <= a) { if (stopF <= f0 + Q) endSource(s); return null; }
    return [a, b];
}
function endSource(s) {
    if (s.ended) return;
    s.ended = true;
    (s.ctx.pendingEnded || (s.ctx.pendingEnded = [])).push(s.self);
}

impl.ConstantSourceNode = {
    construct: function (self, a, s) {
        var c = ctxOf(a[0], "Failed to construct 'ConstantSourceNode'"), o = opt(a[1], "Failed to construct 'ConstantSourceNode'");
        initNode(self, c, { inputs: 0, outputs: 1, channelCount: 2, mode: 'max', interp: 'speakers', kind: 'constant' });
        scheduled(s);
        s.offset = newParam(c, s, 'offset', o.offset === undefined ? 1 : fl(o.offset, 'offset'), -FLT_MAX, FLT_MAX, 'a-rate');
        s.offsetParam = s.offset;
        s.process = function () {
            var r = playRange(s);
            var v = paramValues(slots(s.offsetParam), Q);
            if (!r) return [silence(1)];
            var out = new Float32Array(Q);
            for (var i = r[0]; i < r[1]; i++) out[i] = pv(v, i);
            if (r[1] < Q && s.stopTime * s.ctx.sampleRate < s.ctx.frame + Q) endSource(s);
            return [[out]];
        };
    },
    get_offset: function (self, s) { return s.offsetParam; }
};
impl.GainNode = {
    construct: function (self, a, s) {
        var c = ctxOf(a[0], "Failed to construct 'GainNode'"), o = opt(a[1], "Failed to construct 'GainNode'");
        initNode(self, c, { inputs: 1, outputs: 1, channelCount: 2, mode: 'max', interp: 'speakers', kind: 'gain' });
        applyNodeOptions(s, o, 'GainNode');
        s.gainP = newParam(c, s, 'gain', o.gain === undefined ? 1 : fl(o.gain, 'gain'), -FLT_MAX, FLT_MAX, 'a-rate');
        s.process = function () {
            var inb = inputBus(s, 0), g = paramValues(slots(s.gainP), Q);
            if (inb.silent) return [silence(1)];
            for (var c2 = 0; c2 < inb.length; c2++) { var ch = inb[c2]; for (var i = 0; i < Q; i++) ch[i] *= pv(g, i); }
            return [inb];
        };
    },
    get_gain: function (self, s) { return s.gainP; }
};
