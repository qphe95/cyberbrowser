/* webaudio_impl2.js - the rest of webaudio_impl.js: the processing nodes, AudioWorklet, decoding, install. */

/* ---- AudioBufferSourceNode ---- */
function bufferOf(v, what) {
    if (v === null || v === undefined) return null;
    var bs = isObj(v) ? R.slots(v) : null;
    if (!bs || !bs.ch) throw TE(what + ": The provided value is not of type 'AudioBuffer'.");
    return v;
}
impl.AudioBufferSourceNode = {
    construct: function (self, a, s) {
        var c = ctxOf(a[0], "Failed to construct 'AudioBufferSourceNode'"), o = opt(a[1], "Failed to construct 'AudioBufferSourceNode'");
        initNode(self, c, { inputs: 0, outputs: 1, channelCount: 2, mode: 'max', interp: 'speakers', kind: 'buffersource' });
        scheduled(s);
        s.buf = bufferOf(o.buffer, "Failed to construct 'AudioBufferSourceNode'");
        if (s.buf) s.bufSet = true;
        s.rateP = newParam(c, s, 'playbackRate', o.playbackRate === undefined ? 1 : fl(o.playbackRate, 'playbackRate'), -FLT_MAX, FLT_MAX, 'k-rate', true);
        s.detuneP = newParam(c, s, 'detune', o.detune === undefined ? 0 : fl(o.detune, 'detune'), -FLT_MAX, FLT_MAX, 'k-rate', true);
        s.loop = !!o.loop; s.loopStart = o.loopStart === undefined ? 0 : dbl(o.loopStart, 'loopStart'); s.loopEnd = o.loopEnd === undefined ? 0 : dbl(o.loopEnd, 'loopEnd');
        s.pos = null;
        s.process = function () {
            var rate = paramValues(slots(s.rateP), Q) * Math.pow(2, paramValues(slots(s.detuneP), Q) / 1200);
            var r = playRange(s);
            if (!r || !s.buf) { if (r && !s.buf) { /* (no buffer: silence, still playing) */ } return [silence(1)]; }
            var b = R.slots(s.buf), sr = s.ctx.sampleRate, ratio = b.sampleRate / sr, len = b.length;
            var nch = b.numberOfChannels, out = silence(nch);
            if (s.pos === null) {
                /* (sub-sample start: the first frame's position in the buffer) */
                var startF = s.startTime * sr, first = s.ctx.frame + r[0];
                s.pos = s.offset * b.sampleRate + (first - startF) * ratio * rate;
                s.played = 0;
                if (s.offset * b.sampleRate >= len && !s.loop) { endSource(s); return [silence(1)]; }
            }
            var ls = 0, le = len;
            if (s.loop) {
                ls = s.loopStart * b.sampleRate; le = s.loopEnd * b.sampleRate;
                if (!(s.loopStart >= 0 && s.loopEnd > 0 && s.loopStart < s.loopEnd)) { ls = 0; le = len; }
                if (le > len) le = len;
            }
            var maxPlay = s.duration === Infinity ? Infinity : s.duration * b.sampleRate;
            for (var i = r[0]; i < r[1]; i++) {
                var p = s.pos;
                if (s.loop) {
                    if (p >= le && rate > 0) { p = ls + ((p - ls) % (le - ls)); s.pos = p; }
                    else if (p < ls && rate < 0) { p = le - ((ls - p) % (le - ls)); s.pos = p; }
                } else if (p >= len || p < 0) { endSource(s); break; }
                if (s.played >= maxPlay) { endSource(s); break; }
                var k = Math.floor(p), f = p - k;
                for (var c2 = 0; c2 < nch; c2++) {
                    var d = b.ch[c2], x0 = d[k] || 0, k1 = k + 1;
                    if (s.loop && k1 >= le) k1 = Math.floor(ls);
                    var x1 = k1 < len ? d[k1] : 0;
                    out[c2][i] = f ? x0 + (x1 - x0) * f : x0;
                }
                s.pos += ratio * rate;
                s.played += Math.abs(ratio * rate);
            }
            if (r[1] < Q && s.stopTime * sr < s.ctx.frame + Q) endSource(s);
            return [out];
        };
    },
    get_buffer: function (self, s) { return s.buf; },
    set_buffer: function (self, v, s) {
        var b = bufferOf(v, "Failed to set the 'buffer' property on 'AudioBufferSourceNode'");
        if (b && s.bufSet) throw DE('InvalidStateError', 'The buffer has already been set.');
        if (b) s.bufSet = true;
        s.buf = b;
    },
    get_playbackRate: function (self, s) { return s.rateP; },
    get_detune: function (self, s) { return s.detuneP; },
    get_loop: function (self, s) { return s.loop; },
    set_loop: function (self, v, s) { s.loop = !!v; },
    get_loopStart: function (self, s) { return s.loopStart; },
    set_loopStart: function (self, v, s) { s.loopStart = dbl(v, 'loopStart'); },
    get_loopEnd: function (self, s) { return s.loopEnd; },
    set_loopEnd: function (self, v, s) { s.loopEnd = dbl(v, 'loopEnd'); },
    start: function (self, a, s) { impl.AudioScheduledSourceNode.start(self, a, s); },
    stop: function (self, a, s) { impl.AudioScheduledSourceNode.stop(self, a, s); }
};

/* ---- OscillatorNode, PeriodicWave ---- */
var TABLE = 4096;
function waveTable(real, imag, normalize, partials) {
    var n = Math.min(Math.max(real.length, imag.length), partials + 1), t = new Float32Array(TABLE + 1), max = 0;
    for (var i = 0; i < TABLE; i++) {
        var ph = 2 * Math.PI * i / TABLE, v = 0;
        for (var k = 1; k < n; k++) v += (real[k] || 0) * Math.cos(k * ph) + (imag[k] || 0) * Math.sin(k * ph);
        t[i] = v;
        if (Math.abs(v) > max) max = Math.abs(v);
    }
    if (normalize && max > 0) for (var j = 0; j < TABLE; j++) t[j] /= max;
    t[TABLE] = t[0];
    return t;
}
function builtinCoeffs(type, n) {
    var re = new Float32Array(n), im = new Float32Array(n);
    for (var k = 1; k < n; k++) {
        if (type === 'sine') im[k] = k === 1 ? 1 : 0;
        else if (type === 'square') im[k] = k % 2 ? 4 / (k * Math.PI) : 0;
        else if (type === 'sawtooth') im[k] = (k % 2 ? 2 : -2) / (k * Math.PI);
        else if (type === 'triangle') im[k] = k % 2 ? 8 * Math.sin(k * Math.PI / 2) / (k * k * Math.PI * Math.PI) : 0;
    }
    return { re: re, im: im };
}
var tableCache = Object.create(null);
impl.PeriodicWave = {
    construct: function (self, a, s) {
        ctxOf(a[0], "Failed to construct 'PeriodicWave'");
        var o = opt(a[1], "Failed to construct 'PeriodicWave'");
        var re = o.real !== undefined ? Array.from(o.real).map(Number) : null, im = o.imag !== undefined ? Array.from(o.imag).map(Number) : null;
        if (re && im && re.length !== im.length) throw DE('IndexSizeError', 'The real and imag arrays differ in length.');
        if ((re && re.length < 2) || (im && im.length < 2)) throw DE('IndexSizeError', 'The arrays have fewer than 2 elements.');
        if (!re && !im) { re = [0, 0]; im = [0, 1]; }
        if (!re) re = im.map(function () { return 0; });
        if (!im) im = re.map(function () { return 0; });
        s.re = re; s.im = im; s.normalize = !o.disableNormalization;
    }
};
impl.OscillatorNode = {
    construct: function (self, a, s) {
        var c = ctxOf(a[0], "Failed to construct 'OscillatorNode'"), o = opt(a[1], "Failed to construct 'OscillatorNode'");
        initNode(self, c, { inputs: 0, outputs: 1, channelCount: 2, mode: 'max', interp: 'speakers', kind: 'oscillator' });
        scheduled(s);
        var ny = c.sampleRate / 2;
        s.type = o.type === undefined ? 'sine' : enumv(o.type, ['sine', 'square', 'sawtooth', 'triangle', 'custom'], 'OscillatorType');
        if (s.type === 'custom' && !o.periodicWave) throw DE('InvalidStateError', "A 'custom' oscillator needs a periodicWave.");
        if (o.periodicWave) { s.wave = o.periodicWave; s.type = 'custom'; }
        s.freqP = newParam(c, s, 'frequency', o.frequency === undefined ? 440 : fl(o.frequency, 'frequency'), -ny, ny, 'a-rate');
        s.detuneP = newParam(c, s, 'detune', o.detune === undefined ? 0 : fl(o.detune, 'detune'), -153600, 153600, 'a-rate');
        applyNodeOptions(s, o, "Failed to construct 'OscillatorNode'");
        s.phase = 0;
        s.process = function () {
            var fv = paramValues(slots(s.freqP), Q), dv = paramValues(slots(s.detuneP), Q);
            var r = playRange(s);
            if (!r) return [silence(1)];
            var sr = s.ctx.sampleRate, out = new Float32Array(Q);
            if (s.phase === null || s.phase === 0 && !s.started) {
                s.started = true;
                /* (sub-sample start) */
                var startF = s.startTime * sr, first = s.ctx.frame + r[0];
                s.phase = (first - startF) * pv(fv, r[0]) * Math.pow(2, pv(dv, r[0]) / 1200) / sr;
            }
            for (var i = r[0]; i < r[1]; i++) {
                var f = pv(fv, i) * Math.pow(2, pv(dv, i) / 1200);
                if (!(Math.abs(f) < ny)) { out[i] = 0; continue; }
                var ph = s.phase - Math.floor(s.phase);
                if (s.type === 'sine') out[i] = Math.sin(2 * Math.PI * ph);
                else {
                    var partials = Math.max(1, Math.floor(ny / Math.max(Math.abs(f), 1e-9)));
                    if (partials > 2048) partials = 2048;
                    var t = tableFor(s, partials);
                    var x = ph * TABLE, k = Math.floor(x), fr = x - k;
                    out[i] = t[k] + (t[k + 1] - t[k]) * fr;
                }
                s.phase += f / sr;
            }
            if (r[1] < Q && s.stopTime * sr < s.ctx.frame + Q) endSource(s);
            return [[out]];
        };
    },
    get_type: function (self, s) { return s.type; },
    set_type: function (self, v, s) {
        var t = String(v);
        if (['sine', 'square', 'sawtooth', 'triangle', 'custom'].indexOf(t) < 0) return;
        if (t === 'custom') throw DE('InvalidStateError', "The type can't be set to 'custom'; use setPeriodicWave().");
        s.type = t; s.wave = null;
    },
    get_frequency: function (self, s) { return s.freqP; },
    get_detune: function (self, s) { return s.detuneP; },
    setPeriodicWave: function (self, a, s) {
        var w = a[0], ws = isObj(w) ? R.slots(w) : null;
        if (!ws || !ws.re) throw TE("Failed to execute 'setPeriodicWave': parameter 1 is not of type 'PeriodicWave'.");
        s.wave = w; s.type = 'custom';
    },
    start: function (self, a, s) { impl.AudioScheduledSourceNode.start(self, a, s); },
    stop: function (self, a, s) { impl.AudioScheduledSourceNode.stop(self, a, s); }
};
function tableFor(s, partials) {
    var bucket = Math.pow(2, Math.ceil(Math.log2(partials)));
    if (bucket > partials) bucket = Math.max(1, bucket / 2);
    if (s.type === 'custom') {
        var ws = R.slots(s.wave);
        var key = bucket;
        ws.tables = ws.tables || {};
        return ws.tables[key] || (ws.tables[key] = waveTable(ws.re, ws.im, ws.normalize, bucket));
    }
    var k2 = s.type + ':' + bucket;
    if (!tableCache[k2]) { var c = builtinCoeffs(s.type, bucket + 1); tableCache[k2] = waveTable(c.re, c.im, true, bucket); }
    return tableCache[k2];
}

/* ---- DelayNode ---- */
impl.DelayNode = {
    construct: function (self, a, s) {
        var c = ctxOf(a[0], "Failed to construct 'DelayNode'"), o = opt(a[1], "Failed to construct 'DelayNode'");
        initNode(self, c, { inputs: 1, outputs: 1, channelCount: 2, mode: 'max', interp: 'speakers', kind: 'delay' });
        applyNodeOptions(s, o, 'DelayNode');
        var max = o.maxDelayTime === undefined ? 1 : dbl(o.maxDelayTime, 'maxDelayTime');
        if (!(max > 0 && max < 180)) throw DE('NotSupportedError', 'The maxDelayTime ' + max + ' is outside (0, 180).');
        s.maxDelay = max;
        s.delayP = newParam(c, s, 'delayTime', o.delayTime === undefined ? 0 : fl(o.delayTime, 'delayTime'), 0, max, 'a-rate');
        var size = Math.ceil(max * c.sampleRate) + Q + 2;
        s.ring = []; s.w = 0; s.size = size;
        var ensure = function (n) { while (s.ring.length < n) s.ring.push(new Float32Array(size)); };
        var read = function (nch, dvals, includeNow, inb) {
            var out = silence(nch), sr = s.ctx.sampleRate;
            for (var i = 0; i < Q; i++) {
                var d = pv(dvals, i) * sr;
                if (!includeNow && d < Q) d = Q;     /* (in a cycle: at least a quantum) */
                var pos = s.w + i - d, k = Math.floor(pos), f = pos - k;
                for (var ch = 0; ch < nch; ch++) {
                    var ring = s.ring[ch];
                    var x0 = ring[((k % size) + size) % size], x1 = ring[(((k + 1) % size) + size) % size];
                    out[ch][i] = x0 + (x1 - x0) * f;
                }
            }
            return out;
        };
        s.delayEarly = function () {
            var nch = Math.max(1, s.ring.length);
            ensure(nch);
            return read(nch, paramValues(slots(s.delayP), Q), false)[0] ? read(nch, slots(s.delayP).v, false) : null;
        };
        s.process = function () {
            var inb = inputBus(s, 0), nch = Math.max(inb.length, s.ring.length, 1);
            ensure(nch);
            var dv = paramValues(slots(s.delayP), Q);
            for (var ch = 0; ch < nch; ch++) {
                var src = inb[ch] ? inb[ch] : (inb.length === 1 ? inb[0] : null), ring = s.ring[ch];
                for (var i = 0; i < Q; i++) ring[(s.w + i) % size] = src ? src[i] : 0;
            }
            var out = read(nch, dv, true);
            s.w = (s.w + Q) % size;
            return [out];
        };
    },
    get_delayTime: function (self, s) { return s.delayP; }
};

/* ---- BiquadFilterNode (Audio EQ Cookbook, Web Audio 1.13) ---- */
function biquadCoeffs(type, f0, Q_, G, sr) {
    var nyq = sr / 2, fn = f0 / nyq;
    var A = Math.pow(10, G / 40), w0 = Math.PI * fn, cw = Math.cos(w0), sw = Math.sin(w0);
    var b0, b1, b2, a0, a1, a2, alpha;
    if (fn >= 1 || fn <= 0) {
        /* (edge frequencies: the limits the spec gives) */
        var lim = function (b0_, b1_, b2_) { return [b0_, b1_, b2_, 1, 0, 0]; };
        if (type === 'lowpass') return fn >= 1 ? lim(1, 0, 0) : lim(0, 0, 0);
        if (type === 'highpass') return fn >= 1 ? lim(0, 0, 0) : lim(1, 0, 0);
        if (type === 'lowshelf') return fn >= 1 ? lim(A * A, 0, 0) : lim(1, 0, 0);
        if (type === 'highshelf') return fn >= 1 ? lim(1, 0, 0) : lim(A * A, 0, 0);
        if (type === 'bandpass' || type === 'peaking' || type === 'notch' || type === 'allpass') return type === 'bandpass' ? lim(0, 0, 0) : lim(1, 0, 0);
    }
    switch (type) {
    case 'lowpass': {
        var q = Math.pow(10, Q_ / 20); alpha = sw / (2 * q);
        b0 = (1 - cw) / 2; b1 = 1 - cw; b2 = (1 - cw) / 2; a0 = 1 + alpha; a1 = -2 * cw; a2 = 1 - alpha; break;
    }
    case 'highpass': {
        var q2 = Math.pow(10, Q_ / 20); alpha = sw / (2 * q2);
        b0 = (1 + cw) / 2; b1 = -(1 + cw); b2 = (1 + cw) / 2; a0 = 1 + alpha; a1 = -2 * cw; a2 = 1 - alpha; break;
    }
    case 'bandpass':
        if (Q_ <= 0) return [1, 0, 0, 1, 0, 0];
        alpha = sw / (2 * Q_); b0 = alpha; b1 = 0; b2 = -alpha; a0 = 1 + alpha; a1 = -2 * cw; a2 = 1 - alpha; break;
    case 'notch':
        if (Q_ <= 0) return [0, 0, 0, 1, 0, 0];
        alpha = sw / (2 * Q_); b0 = 1; b1 = -2 * cw; b2 = 1; a0 = 1 + alpha; a1 = -2 * cw; a2 = 1 - alpha; break;
    case 'allpass':
        if (Q_ <= 0) return [-1, 0, 0, 1, 0, 0];
        alpha = sw / (2 * Q_); b0 = 1 - alpha; b1 = -2 * cw; b2 = 1 + alpha; a0 = 1 + alpha; a1 = -2 * cw; a2 = 1 - alpha; break;
    case 'peaking':
        if (Q_ <= 0) return [A * A, 0, 0, 1, 0, 0];
        alpha = sw / (2 * Q_); b0 = 1 + alpha * A; b1 = -2 * cw; b2 = 1 - alpha * A; a0 = 1 + alpha / A; a1 = -2 * cw; a2 = 1 - alpha / A; break;
    case 'lowshelf': {
        var S = 1; alpha = sw / 2 * Math.sqrt((A + 1 / A) * (1 / S - 1) + 2); var sa = 2 * Math.sqrt(A) * alpha;
        b0 = A * ((A + 1) - (A - 1) * cw + sa); b1 = 2 * A * ((A - 1) - (A + 1) * cw); b2 = A * ((A + 1) - (A - 1) * cw - sa);
        a0 = (A + 1) + (A - 1) * cw + sa; a1 = -2 * ((A - 1) + (A + 1) * cw); a2 = (A + 1) + (A - 1) * cw - sa; break;
    }
    case 'highshelf': {
        var S2 = 1; alpha = sw / 2 * Math.sqrt((A + 1 / A) * (1 / S2 - 1) + 2); var sb = 2 * Math.sqrt(A) * alpha;
        b0 = A * ((A + 1) + (A - 1) * cw + sb); b1 = -2 * A * ((A - 1) + (A + 1) * cw); b2 = A * ((A + 1) + (A - 1) * cw - sb);
        a0 = (A + 1) - (A - 1) * cw + sb; a1 = 2 * ((A - 1) - (A + 1) * cw); a2 = (A + 1) - (A - 1) * cw - sb; break;
    }
    }
    return [b0 / a0, b1 / a0, b2 / a0, 1, a1 / a0, a2 / a0];
}
function freqResponse(b, a, freqs, mag, phase, sr) {
    for (var i = 0; i < freqs.length; i++) {
        var f = freqs[i];
        if (!(f >= 0 && f <= sr / 2)) { mag[i] = NaN; phase[i] = NaN; continue; }
        var w = Math.PI * f / (sr / 2);
        var nr = 0, ni = 0, dr = 0, di = 0;
        for (var k = 0; k < b.length; k++) { nr += b[k] * Math.cos(-k * w); ni += b[k] * Math.sin(-k * w); }
        for (var j = 0; j < a.length; j++) { dr += a[j] * Math.cos(-j * w); di += a[j] * Math.sin(-j * w); }
        var den = dr * dr + di * di, rr = (nr * dr + ni * di) / den, ri = (ni * dr - nr * di) / den;
        mag[i] = Math.sqrt(rr * rr + ri * ri);
        phase[i] = Math.atan2(ri, rr);
    }
}
function f32arg(v, what) {
    if (!(v instanceof Float32Array)) throw TE("Failed to execute 'getFrequencyResponse': " + what + " is not of type 'Float32Array'.");
    return v;
}
impl.BiquadFilterNode = {
    construct: function (self, a, s) {
        var c = ctxOf(a[0], "Failed to construct 'BiquadFilterNode'"), o = opt(a[1], "Failed to construct 'BiquadFilterNode'");
        initNode(self, c, { inputs: 1, outputs: 1, channelCount: 2, mode: 'max', interp: 'speakers', kind: 'biquad' });
        applyNodeOptions(s, o, 'BiquadFilterNode');
        var ny = c.sampleRate / 2;
        s.type = o.type === undefined ? 'lowpass' : enumv(o.type, ['lowpass', 'highpass', 'bandpass', 'lowshelf', 'highshelf', 'peaking', 'notch', 'allpass'], 'BiquadFilterType');
        s.freqP = newParam(c, s, 'frequency', o.frequency === undefined ? 350 : fl(o.frequency, 'frequency'), 0, ny, 'a-rate');
        s.detuneP = newParam(c, s, 'detune', o.detune === undefined ? 0 : fl(o.detune, 'detune'), -1200 * Math.log2(FLT_MAX), 1200 * Math.log2(FLT_MAX), 'a-rate');
        s.QP = newParam(c, s, 'Q', o.Q === undefined ? 1 : fl(o.Q, 'Q'), -FLT_MAX, FLT_MAX, 'a-rate');
        s.gainP = newParam(c, s, 'gain', o.gain === undefined ? 0 : fl(o.gain, 'gain'), -FLT_MAX, 40 * Math.log10(FLT_MAX), 'a-rate');
        s.st = [];
        s.process = function () {
            var inb = inputBus(s, 0), sr = s.ctx.sampleRate;
            var fv = paramValues(slots(s.freqP), Q), dv = paramValues(slots(s.detuneP), Q), qv = paramValues(slots(s.QP), Q), gv = paramValues(slots(s.gainP), Q);
            var constant = typeof fv === 'number' && typeof dv === 'number' && typeof qv === 'number' && typeof gv === 'number';
            var co = constant ? biquadCoeffs(s.type, Math.min(ny, fv * Math.pow(2, dv / 1200)), qv, gv, sr) : null;
            if (inb.silent && !s.st.some(function (z) { return z && (z[0] || z[1] || z[2] || z[3]); })) return [silence(1)];
            var out = silence(inb.length);
            for (var ch = 0; ch < inb.length; ch++) {
                var z = s.st[ch] || (s.st[ch] = [0, 0, 0, 0]), x = inb[ch], y = out[ch];
                for (var i = 0; i < Q; i++) {
                    var k = co || biquadCoeffs(s.type, Math.min(ny, pv(fv, i) * Math.pow(2, pv(dv, i) / 1200)), pv(qv, i), pv(gv, i), sr);
                    var v = k[0] * x[i] + k[1] * z[0] + k[2] * z[1] - k[4] * z[2] - k[5] * z[3];
                    z[1] = z[0]; z[0] = x[i]; z[3] = z[2]; z[2] = v;
                    y[i] = v;
                }
            }
            return [out];
        };
    },
    get_type: function (self, s) { return s.type; },
    set_type: function (self, v, s) { var t = String(v); if (['lowpass', 'highpass', 'bandpass', 'lowshelf', 'highshelf', 'peaking', 'notch', 'allpass'].indexOf(t) >= 0) s.type = t; },
    get_frequency: function (self, s) { return s.freqP; },
    get_detune: function (self, s) { return s.detuneP; },
    get_Q: function (self, s) { return s.QP; },
    get_gain: function (self, s) { return s.gainP; },
    getFrequencyResponse: function (self, a, s) {
        var fr = f32arg(a[0], 'frequencyHz'), mag = f32arg(a[1], 'magResponse'), ph = f32arg(a[2], 'phaseResponse');
        if (mag.length < fr.length || ph.length < fr.length) throw DE('InvalidAccessError', 'The response arrays are shorter than the frequency array.');
        var sr = s.ctx.sampleRate;
        var k = biquadCoeffs(s.type, Math.min(sr / 2, slots(s.freqP).v * Math.pow(2, slots(s.detuneP).v / 1200)), slots(s.QP).v, slots(s.gainP).v, sr);
        var m = new Float64Array(fr.length), p = new Float64Array(fr.length);
        freqResponse([k[0], k[1], k[2]], [1, k[4], k[5]], fr, m, p, sr);
        for (var i = 0; i < fr.length; i++) { mag[i] = m[i]; ph[i] = p[i]; }
    }
};

/* ---- IIRFilterNode ---- */
impl.IIRFilterNode = {
    construct: function (self, a, s) {
        var c = ctxOf(a[0], "Failed to construct 'IIRFilterNode'");
        var o = a[1];
        if (!isObj(o)) throw TE("Failed to construct 'IIRFilterNode': 2 arguments required.");
        if (o.feedforward === undefined) throw TE("Failed to construct 'IIRFilterNode': required member feedforward is undefined.");
        if (o.feedback === undefined) throw TE("Failed to construct 'IIRFilterNode': required member feedback is undefined.");
        var ff = Array.from(o.feedforward).map(function (x) { return dbl(x, 'feedforward'); }), fb = Array.from(o.feedback).map(function (x) { return dbl(x, 'feedback'); });
        if (!ff.length || ff.length > 20) throw DE('NotSupportedError', 'The feedforward length ' + ff.length + ' is outside [1, 20].');
        if (!fb.length || fb.length > 20) throw DE('NotSupportedError', 'The feedback length ' + fb.length + ' is outside [1, 20].');
        if (ff.every(function (x) { return x === 0; })) throw DE('InvalidStateError', 'The feedforward coefficients are all zero.');
        if (fb[0] === 0) throw DE('InvalidStateError', 'The first feedback coefficient is zero.');
        initNode(self, c, { inputs: 1, outputs: 1, channelCount: 2, mode: 'max', interp: 'speakers', kind: 'iir' });
        applyNodeOptions(s, o, 'IIRFilterNode');
        var a0 = fb[0];
        s.b = ff.map(function (x) { return x / a0; }); s.a = fb.map(function (x) { return x / a0; });
        s.st = [];
        s.process = function () {
            var inb = inputBus(s, 0), out = silence(inb.length), nb = s.b.length, na = s.a.length;
            for (var ch = 0; ch < inb.length; ch++) {
                var st = s.st[ch] || (s.st[ch] = { x: new Float64Array(32), y: new Float64Array(32), i: 0 }), x = inb[ch], y = out[ch];
                for (var i = 0; i < Q; i++) {
                    st.i = (st.i + 31) & 31;
                    st.x[st.i] = x[i];
                    var v = 0;
                    for (var k = 0; k < nb; k++) v += s.b[k] * st.x[(st.i + k) & 31];
                    for (var j = 1; j < na; j++) v -= s.a[j] * st.y[(st.i + j) & 31];
                    st.y[st.i] = v;
                    y[i] = v;
                }
            }
            return [out];
        };
    },
    getFrequencyResponse: function (self, a, s) {
        var fr = f32arg(a[0], 'frequencyHz'), mag = f32arg(a[1], 'magResponse'), ph = f32arg(a[2], 'phaseResponse');
        if (mag.length < fr.length || ph.length < fr.length) throw DE('InvalidAccessError', 'The response arrays are shorter than the frequency array.');
        var m = new Float64Array(fr.length), p = new Float64Array(fr.length);
        freqResponse(s.b, s.a, fr, m, p, s.ctx.sampleRate);
        for (var i = 0; i < fr.length; i++) { mag[i] = m[i]; ph[i] = p[i]; }
    }
};

/* ---- WaveShaperNode ---- */
impl.WaveShaperNode = {
    construct: function (self, a, s) {
        var c = ctxOf(a[0], "Failed to construct 'WaveShaperNode'"), o = opt(a[1], "Failed to construct 'WaveShaperNode'");
        initNode(self, c, { inputs: 1, outputs: 1, channelCount: 2, mode: 'max', interp: 'speakers', kind: 'shaper' });
        applyNodeOptions(s, o, 'WaveShaperNode');
        s.curve = null;
        if (o.curve !== undefined && o.curve !== null) impl.WaveShaperNode.set_curve(self, Float32Array.from(o.curve), s);
        s.oversample = o.oversample === undefined ? 'none' : enumv(o.oversample, ['none', '2x', '4x'], 'OverSampleType');
        s.process = function () {
            var inb = inputBus(s, 0);
            if (!s.curve) return [inb.silent ? silence(1) : inb];
            var cv = s.curve, n = cv.length, out = silence(inb.length);
            for (var ch = 0; ch < inb.length; ch++) {
                var x = inb[ch], y = out[ch];
                for (var i = 0; i < Q; i++) {
                    var v = (n - 1) / 2 * (x[i] + 1);
                    if (v <= 0) y[i] = cv[0];
                    else if (v >= n - 1) y[i] = cv[n - 1];
                    else { var k = Math.floor(v), f = v - k; y[i] = (1 - f) * cv[k] + f * cv[k + 1]; }
                }
            }
            return [out];
        };
    },
    get_curve: function (self, s) { return s.curve; },
    set_curve: function (self, v, s) {
        if (v === null || v === undefined) { s.curve = null; return; }
        if (!(v instanceof Float32Array)) throw TE("Failed to set the 'curve' property on 'WaveShaperNode': The provided value is not of type 'Float32Array'.");
        if (v.length < 2) throw DE('InvalidStateError', 'The curve has fewer than 2 values.');
        if (s.curveSet) throw DE('InvalidStateError', 'The curve has already been set.');
        s.curveSet = true;
        s.curve = new Float32Array(v);
    },
    get_oversample: function (self, s) { return s.oversample; },
    set_oversample: function (self, v, s) { var t = String(v); if (['none', '2x', '4x'].indexOf(t) >= 0) s.oversample = t; }
};

/* ---- StereoPannerNode (equal power, Web Audio 1.31) ---- */
impl.StereoPannerNode = {
    construct: function (self, a, s) {
        var c = ctxOf(a[0], "Failed to construct 'StereoPannerNode'"), o = opt(a[1], "Failed to construct 'StereoPannerNode'");
        initNode(self, c, { inputs: 1, outputs: 1, channelCount: 2, mode: 'clamped-max', interp: 'speakers', kind: 'stereopanner' });
        s.maxCount = 2; s.noMax = true;
        applyNodeOptions(s, o, 'StereoPannerNode');
        s.panP = newParam(c, s, 'pan', o.pan === undefined ? 0 : fl(o.pan, 'pan'), -1, 1, 'a-rate');
        s.process = function () {
            var inb = inputBus(s, 0), pan = paramValues(slots(s.panP), Q);
            var L = new Float32Array(Q), Rr = new Float32Array(Q);
            for (var i = 0; i < Q; i++) {
                var p = pv(pan, i);
                if (inb.length === 1) {
                    var x = (p + 1) / 2, gl = Math.cos(x * Math.PI / 2), gr = Math.sin(x * Math.PI / 2);
                    L[i] = inb[0][i] * gl; Rr[i] = inb[0][i] * gr;
                } else {
                    var xx = p <= 0 ? p + 1 : p, gl2 = Math.cos(xx * Math.PI / 2), gr2 = Math.sin(xx * Math.PI / 2);
                    if (p <= 0) { L[i] = inb[0][i] + inb[1][i] * gl2; Rr[i] = inb[1][i] * gr2; }
                    else { L[i] = inb[0][i] * gl2; Rr[i] = inb[1][i] + inb[0][i] * gr2; }
                }
            }
            return [[L, Rr]];
        };
    },
    get_pan: function (self, s) { return s.panP; }
};

/* ---- ChannelSplitterNode, ChannelMergerNode ---- */
impl.ChannelSplitterNode = {
    construct: function (self, a, s) {
        var c = ctxOf(a[0], "Failed to construct 'ChannelSplitterNode'"), o = opt(a[1], "Failed to construct 'ChannelSplitterNode'");
        var n = o.numberOfOutputs === undefined ? 6 : ulong(o.numberOfOutputs);
        if (!(n >= 1 && n <= 32)) throw DE('IndexSizeError', 'The number of outputs ' + n + ' is outside [1, 32].');
        initNode(self, c, { inputs: 1, outputs: n, channelCount: n, mode: 'explicit', interp: 'discrete', kind: 'splitter' });
        if (o.channelCount !== undefined && ulong(o.channelCount) !== n) throw DE('InvalidStateError', "A ChannelSplitterNode's channelCount is its number of outputs.");
        if (o.channelCountMode !== undefined && String(o.channelCountMode) !== 'explicit') throw DE('InvalidStateError', "A ChannelSplitterNode's channelCountMode is 'explicit'.");
        if (o.channelInterpretation !== undefined && String(o.channelInterpretation) !== 'discrete') throw DE('InvalidStateError', "A ChannelSplitterNode's channelInterpretation is 'discrete'.");
        s.fixedCount = s.fixedMode = s.fixedInterp = true;
        s.process = function () {
            var inb = inputBus(s, 0), outs = [];
            for (var i = 0; i < n; i++) outs.push([inb[i] ? inb[i] : new Float32Array(Q)]);
            return outs;
        };
    }
};
impl.ChannelMergerNode = {
    construct: function (self, a, s) {
        var c = ctxOf(a[0], "Failed to construct 'ChannelMergerNode'"), o = opt(a[1], "Failed to construct 'ChannelMergerNode'");
        var n = o.numberOfInputs === undefined ? 6 : ulong(o.numberOfInputs);
        if (!(n >= 1 && n <= 32)) throw DE('IndexSizeError', 'The number of inputs ' + n + ' is outside [1, 32].');
        initNode(self, c, { inputs: n, outputs: 1, channelCount: 1, mode: 'explicit', interp: 'speakers', kind: 'merger' });
        if (o.channelCount !== undefined && ulong(o.channelCount) !== 1) throw DE('InvalidStateError', "A ChannelMergerNode's channelCount is 1.");
        if (o.channelCountMode !== undefined && String(o.channelCountMode) !== 'explicit') throw DE('InvalidStateError', "A ChannelMergerNode's channelCountMode is 'explicit'.");
        if (o.channelInterpretation !== undefined) setChannelInterp(s, enumv(o.channelInterpretation, ['speakers', 'discrete'], 'ChannelInterpretation'));
        s.fixedCount = s.fixedMode = true;
        s.process = function () {
            var out = [];
            for (var i = 0; i < n; i++) out.push(inputBus(s, i)[0]);
            return [out];
        };
    }
};

/* ---- ConvolverNode ---- */
function convNormScale(bs) {
    var power = 0, n = bs.length, nch = bs.numberOfChannels;
    for (var c = 0; c < nch; c++) { var d = bs.ch[c]; for (var i = 0; i < n; i++) power += d[i] * d[i]; }
    power = Math.sqrt(power / (nch * n));
    if (!isFinite(power) || power < 0.000125) power = 0.000125;
    var scale = 1 / power;
    scale *= 0.00125;   /* (GainCalibration) */
    if (bs.sampleRate) scale *= bs.sampleRate / bs.sampleRate;
    if (nch === 4) scale *= 0.5;
    return scale;
}
impl.ConvolverNode = {
    construct: function (self, a, s) {
        var c = ctxOf(a[0], "Failed to construct 'ConvolverNode'"), o = opt(a[1], "Failed to construct 'ConvolverNode'");
        initNode(self, c, { inputs: 1, outputs: 1, channelCount: 2, mode: 'clamped-max', interp: 'speakers', kind: 'convolver' });
        s.maxCount = 2; s.noMax = true;
        applyNodeOptions(s, o, 'ConvolverNode');
        s.normalize = !o.disableNormalization;
        s.buf = null; s.hist = [];
        if (o.buffer !== undefined && o.buffer !== null) impl.ConvolverNode.set_buffer(self, o.buffer, s);
        s.process = function () {
            var inb = inputBus(s, 0);
            if (!s.buf) return [silence(inb.length > 1 ? 2 : 1)];
            var bs = R.slots(s.buf), k = bs.ch, n = bs.length, nk = k.length, scale = s.scale;
            var outCh = nk === 1 && inb.length === 1 ? 1 : 2;
            var out = silence(outCh);
            var ins = inb.length === 1 ? [inb[0], inb[0]] : [inb[0], inb[1]];
            /* (history: the last n-1 input frames, per input channel) */
            for (var ci = 0; ci < 2; ci++) {
                var h = s.hist[ci];
                if (!h || h.length !== n + Q) { var nh = new Float32Array(n + Q); if (h) nh.set(h.subarray(Math.max(0, h.length - n - Q))); s.hist[ci] = h = nh; }
                h.copyWithin(0, Q);
                h.set(ins[ci], n);
            }
            var pair = function (inCh, kern, dst) {
                var h = s.hist[inCh], kd = k[kern];
                for (var i = 0; i < Q; i++) {
                    var acc = 0, base = n + i;
                    for (var j = 0; j < n; j++) acc += kd[j] * h[base - j];
                    dst[i] += acc * scale;
                }
            };
            if (outCh === 1) pair(0, 0, out[0]);
            else if (nk === 1) { pair(0, 0, out[0]); pair(inb.length === 1 ? 0 : 1, 0, out[1]); }
            else if (nk === 2) { pair(0, 0, out[0]); pair(inb.length === 1 ? 0 : 1, 1, out[1]); }
            else { pair(0, 0, out[0]); pair(0, 1, out[1]); pair(1, 2, out[0]); pair(1, 3, out[1]); }
            return [out];
        };
    },
    get_buffer: function (self, s) { return s.buf; },
    set_buffer: function (self, v, s) {
        var b = bufferOf(v, "Failed to set the 'buffer' property on 'ConvolverNode'");
        if (b) {
            var bs = R.slots(b);
            if ([1, 2, 4].indexOf(bs.numberOfChannels) < 0) throw DE('NotSupportedError', 'The buffer has ' + bs.numberOfChannels + ' channels.');
            if (bs.sampleRate !== s.ctx.sampleRate) throw DE('NotSupportedError', "The buffer's sample rate is not the context's.");
            s.scale = s.normalize ? convNormScale(bs) : 1;
        }
        s.buf = b;
        s.hist = [];
    },
    get_normalize: function (self, s) { return s.normalize; },
    set_normalize: function (self, v, s) { s.normalize = !!v; }
};

/* ---- DynamicsCompressorNode (a passthrough with its parameters) ---- */
impl.DynamicsCompressorNode = {
    construct: function (self, a, s) {
        var c = ctxOf(a[0], "Failed to construct 'DynamicsCompressorNode'"), o = opt(a[1], "Failed to construct 'DynamicsCompressorNode'");
        initNode(self, c, { inputs: 1, outputs: 1, channelCount: 2, mode: 'clamped-max', interp: 'speakers', kind: 'compressor' });
        s.maxCount = 2; s.noMax = true;
        applyNodeOptions(s, o, 'DynamicsCompressorNode');
        s.thresholdP = newParam(c, s, 'threshold', o.threshold === undefined ? -24 : fl(o.threshold, 'threshold'), -100, 0, 'k-rate', true);
        s.kneeP = newParam(c, s, 'knee', o.knee === undefined ? 30 : fl(o.knee, 'knee'), 0, 40, 'k-rate', true);
        s.ratioP = newParam(c, s, 'ratio', o.ratio === undefined ? 12 : fl(o.ratio, 'ratio'), 1, 20, 'k-rate', true);
        s.attackP = newParam(c, s, 'attack', o.attack === undefined ? 0.003 : fl(o.attack, 'attack'), 0, 1, 'k-rate', true);
        s.releaseP = newParam(c, s, 'release', o.release === undefined ? 0.25 : fl(o.release, 'release'), 0, 1, 'k-rate', true);
        s.reduction = 0;
        s.process = function () {
            ['thresholdP', 'kneeP', 'ratioP', 'attackP', 'releaseP'].forEach(function (k) { paramValues(slots(s[k]), Q); });
            var inb = inputBus(s, 0);
            return [inb];
        };
    },
    get_threshold: function (self, s) { return s.thresholdP; },
    get_knee: function (self, s) { return s.kneeP; },
    get_ratio: function (self, s) { return s.ratioP; },
    get_attack: function (self, s) { return s.attackP; },
    get_release: function (self, s) { return s.releaseP; },
    get_reduction: function (self, s) { return s.reduction; }
};

/* ---- PannerNode (equal power; HRTF as equal power) ---- */
var DIST = ['linear', 'inverse', 'exponential'], PANMODEL = ['equalpower', 'HRTF'];
impl.PannerNode = {
    construct: function (self, a, s) {
        var c = ctxOf(a[0], "Failed to construct 'PannerNode'"), o = opt(a[1], "Failed to construct 'PannerNode'");
        initNode(self, c, { inputs: 1, outputs: 1, channelCount: 2, mode: 'clamped-max', interp: 'speakers', kind: 'panner' });
        s.maxCount = 2; s.noMax = true;
        applyNodeOptions(s, o, 'PannerNode');
        s.panningModel = o.panningModel === undefined ? 'equalpower' : enumv(o.panningModel, PANMODEL, 'PanningModelType');
        s.distanceModel = o.distanceModel === undefined ? 'inverse' : enumv(o.distanceModel, DIST, 'DistanceModelType');
        var P = function (k, d) { return newParam(c, s, k, o[k] === undefined ? d : fl(o[k], k), -FLT_MAX, FLT_MAX, 'a-rate'); };
        s.pX = P('positionX', 0); s.pY = P('positionY', 0); s.pZ = P('positionZ', 0);
        s.oX = P('orientationX', 1); s.oY = P('orientationY', 0); s.oZ = P('orientationZ', 0);
        s.refDistance = o.refDistance === undefined ? 1 : dbl(o.refDistance, 'refDistance');
        if (s.refDistance < 0) throw new RangeError("Failed to construct 'PannerNode': refDistance is negative.");
        s.maxDistance = o.maxDistance === undefined ? 10000 : dbl(o.maxDistance, 'maxDistance');
        if (!(s.maxDistance > 0)) throw new RangeError("Failed to construct 'PannerNode': maxDistance is not positive.");
        s.rolloffFactor = o.rolloffFactor === undefined ? 1 : dbl(o.rolloffFactor, 'rolloffFactor');
        if (s.rolloffFactor < 0) throw new RangeError("Failed to construct 'PannerNode': rolloffFactor is negative.");
        s.coneInnerAngle = o.coneInnerAngle === undefined ? 360 : dbl(o.coneInnerAngle, 'coneInnerAngle');
        s.coneOuterAngle = o.coneOuterAngle === undefined ? 360 : dbl(o.coneOuterAngle, 'coneOuterAngle');
        s.coneOuterGain = o.coneOuterGain === undefined ? 0 : dbl(o.coneOuterGain, 'coneOuterGain');
        if (s.coneOuterGain < 0 || s.coneOuterGain > 1) throw DE('InvalidStateError', 'coneOuterGain is outside [0, 1].');
        s.process = function () {
            var inb = inputBus(s, 0), ls = slots(s.ctx.listener), i;
            var vals = {}, keys = ['pX', 'pY', 'pZ', 'oX', 'oY', 'oZ'];
            keys.forEach(function (k) { vals[k] = paramValues(slots(s[k]), Q); });
            var lk = ['positionX', 'positionY', 'positionZ', 'forwardX', 'forwardY', 'forwardZ', 'upX', 'upY', 'upZ'], lv = {};
            lk.forEach(function (k) { lv[k] = paramValues(slots(ls[k]), Q); });
            var L = new Float32Array(Q), Rr = new Float32Array(Q);
            for (i = 0; i < Q; i++) {
                var sx = pv(vals.pX, i) - pv(lv.positionX, i), sy = pv(vals.pY, i) - pv(lv.positionY, i), sz = pv(vals.pZ, i) - pv(lv.positionZ, i);
                var dist = Math.sqrt(sx * sx + sy * sy + sz * sz);
                /* (azimuth, Web Audio 6.1) */
                var fx = pv(lv.forwardX, i), fy = pv(lv.forwardY, i), fz = pv(lv.forwardZ, i), ux = pv(lv.upX, i), uy = pv(lv.upY, i), uz = pv(lv.upZ, i);
                var az = 0;
                if (dist > 0) {
                    var nx = sx / dist, ny = sy / dist, nz = sz / dist;
                    var rx = fy * uz - fz * uy, ry = fz * ux - fx * uz, rz = fx * uy - fy * ux;
                    var rl = Math.sqrt(rx * rx + ry * ry + rz * rz) || 1; rx /= rl; ry /= rl; rz /= rl;
                    var upx = ry * fz - rz * fy, upy = rz * fx - rx * fz, upz = rx * fy - ry * fx;
                    var ul = Math.sqrt(upx * upx + upy * upy + upz * upz) || 1; upx /= ul; upy /= ul; upz /= ul;
                    var ud = nx * upx + ny * upy + nz * upz;
                    var px = nx - ud * upx, py = ny - ud * upy, pz = nz - ud * upz;
                    var pl = Math.sqrt(px * px + py * py + pz * pz);
                    if (pl > 0) {
                        px /= pl; py /= pl; pz /= pl;
                        az = 180 * Math.acos(Math.max(-1, Math.min(1, px * rx + py * ry + pz * rz))) / Math.PI;
                        var fl2 = Math.sqrt(fx * fx + fy * fy + fz * fz) || 1;
                        var frontBack = px * fx / fl2 + py * fy / fl2 + pz * fz / fl2;
                        az = frontBack < 0 ? 360 - az : az;
                        az = az >= 0 && az <= 270 ? 90 - az : 450 - az;
                    }
                }
                if (az > 90) az = 180 - az; else if (az < -90) az = -180 - az;
                /* (distance gain) */
                var g = 1, rd = s.refDistance, md = s.maxDistance, rf = s.rolloffFactor;
                if (s.distanceModel === 'linear') { var dd = Math.max(Math.min(dist, md), rd); g = md === rd ? 1 - rf : 1 - Math.min(rf, 1) * (dd - rd) / (md - rd); }
                else if (s.distanceModel === 'inverse') { var d2 = Math.max(dist, rd); g = rd === 0 && d2 === 0 ? 1 : rd / (rd + rf * (d2 - rd)); }
                else { var d3 = Math.max(dist, rd); g = rd === 0 ? 0 : Math.pow(d3 / rd, -rf); }
                /* (cone gain) */
                var ox = pv(vals.oX, i), oy = pv(vals.oY, i), oz = pv(vals.oZ, i), ol = Math.sqrt(ox * ox + oy * oy + oz * oz);
                if (ol > 0 && dist > 0 && !(s.coneInnerAngle === 360 && s.coneOuterAngle === 360)) {
                    var ang = 180 * Math.acos(Math.max(-1, Math.min(1, -(sx * ox + sy * oy + sz * oz) / (dist * ol)))) / Math.PI;
                    var ai = Math.abs(s.coneInnerAngle) / 2, ao = Math.abs(s.coneOuterAngle) / 2;
                    if (ang > ao) g *= s.coneOuterGain;
                    else if (ang > ai) g *= 1 + (s.coneOuterGain - 1) * (ang - ai) / (ao - ai);
                }
                var x = inb.length === 1 ? (az + 90) / 180 : (az <= 0 ? (az + 90) / 90 : az / 90);
                var gl = Math.cos(x * Math.PI / 2), gr = Math.sin(x * Math.PI / 2);
                if (inb.length === 1) { L[i] = inb[0][i] * gl * g; Rr[i] = inb[0][i] * gr * g; }
                else if (az <= 0) { L[i] = (inb[0][i] + inb[1][i] * gl) * g; Rr[i] = inb[1][i] * gr * g; }
                else { L[i] = inb[0][i] * gl * g; Rr[i] = (inb[1][i] + inb[0][i] * gr) * g; }
            }
            return [[L, Rr]];
        };
    },
    get_panningModel: function (self, s) { return s.panningModel; },
    set_panningModel: function (self, v, s) { if (PANMODEL.indexOf(String(v)) >= 0) s.panningModel = String(v); },
    get_distanceModel: function (self, s) { return s.distanceModel; },
    set_distanceModel: function (self, v, s) { if (DIST.indexOf(String(v)) >= 0) s.distanceModel = String(v); },
    get_positionX: function (self, s) { return s.pX; }, get_positionY: function (self, s) { return s.pY; }, get_positionZ: function (self, s) { return s.pZ; },
    get_orientationX: function (self, s) { return s.oX; }, get_orientationY: function (self, s) { return s.oY; }, get_orientationZ: function (self, s) { return s.oZ; },
    get_refDistance: function (self, s) { return s.refDistance; },
    set_refDistance: function (self, v, s) { var x = dbl(v, 'refDistance'); if (x < 0) throw new RangeError('refDistance is negative.'); s.refDistance = x; },
    get_maxDistance: function (self, s) { return s.maxDistance; },
    set_maxDistance: function (self, v, s) { var x = dbl(v, 'maxDistance'); if (!(x > 0)) throw new RangeError('maxDistance is not positive.'); s.maxDistance = x; },
    get_rolloffFactor: function (self, s) { return s.rolloffFactor; },
    set_rolloffFactor: function (self, v, s) { var x = dbl(v, 'rolloffFactor'); if (x < 0) throw new RangeError('rolloffFactor is negative.'); s.rolloffFactor = x; },
    get_coneInnerAngle: function (self, s) { return s.coneInnerAngle; }, set_coneInnerAngle: function (self, v, s) { s.coneInnerAngle = dbl(v, 'coneInnerAngle'); },
    get_coneOuterAngle: function (self, s) { return s.coneOuterAngle; }, set_coneOuterAngle: function (self, v, s) { s.coneOuterAngle = dbl(v, 'coneOuterAngle'); },
    get_coneOuterGain: function (self, s) { return s.coneOuterGain; },
    set_coneOuterGain: function (self, v, s) { var x = dbl(v, 'coneOuterGain'); if (x < 0 || x > 1) throw DE('InvalidStateError', 'coneOuterGain is outside [0, 1].'); s.coneOuterGain = x; },
    setPosition: function (self, a, s) { slots(s.pX).v = fl(a[0], 'x'); slots(s.pY).v = fl(a[1], 'y'); slots(s.pZ).v = fl(a[2], 'z'); slots(s.pX).base = slots(s.pX).v; slots(s.pY).base = slots(s.pY).v; slots(s.pZ).base = slots(s.pZ).v; },
    setOrientation: function (self, a, s) { slots(s.oX).v = slots(s.oX).base = fl(a[0], 'x'); slots(s.oY).v = slots(s.oY).base = fl(a[1], 'y'); slots(s.oZ).v = slots(s.oZ).base = fl(a[2], 'z'); }
};

/* ---- AnalyserNode ---- */
function fft(re, im) {
    var n = re.length, i, j = 0;
    for (i = 1; i < n; i++) {
        var bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) { var t = re[i]; re[i] = re[j]; re[j] = t; t = im[i]; im[i] = im[j]; im[j] = t; }
    }
    for (var len = 2; len <= n; len <<= 1) {
        var ang = -2 * Math.PI / len, wr = Math.cos(ang), wi = Math.sin(ang);
        for (i = 0; i < n; i += len) {
            var cr = 1, ci = 0;
            for (var k = 0; k < len / 2; k++) {
                var ar = re[i + k], ai = im[i + k], br = re[i + k + len / 2] * cr - im[i + k + len / 2] * ci, bi = re[i + k + len / 2] * ci + im[i + k + len / 2] * cr;
                re[i + k] = ar + br; im[i + k] = ai + bi; re[i + k + len / 2] = ar - br; im[i + k + len / 2] = ai - bi;
                var nr = cr * wr - ci * wi; ci = cr * wi + ci * wr; cr = nr;
            }
        }
    }
}
impl.AnalyserNode = {
    construct: function (self, a, s) {
        var c = ctxOf(a[0], "Failed to construct 'AnalyserNode'"), o = opt(a[1], "Failed to construct 'AnalyserNode'");
        initNode(self, c, { inputs: 1, outputs: 1, channelCount: 2, mode: 'max', interp: 'speakers', kind: 'analyser' });
        applyNodeOptions(s, o, 'AnalyserNode');
        s.alwaysRun = true;
        s.fftSize = 2048; s.minDecibels = -100; s.maxDecibels = -30; s.smoothing = 0.8;
        if (o.fftSize !== undefined) impl.AnalyserNode.set_fftSize(self, o.fftSize, s);
        var mn = o.minDecibels === undefined ? -100 : dbl(o.minDecibels, 'minDecibels'), mx = o.maxDecibels === undefined ? -30 : dbl(o.maxDecibels, 'maxDecibels');
        if (mn >= mx) throw DE('IndexSizeError', 'minDecibels is not less than maxDecibels.');
        s.minDecibels = mn; s.maxDecibels = mx;
        if (o.smoothingTimeConstant !== undefined) impl.AnalyserNode.set_smoothingTimeConstant(self, o.smoothingTimeConstant, s);
        s.ring = new Float32Array(32768); s.w = 0; s.prev = new Float32Array(16384); s.lastFrame = -1; s.mags = null;
        s.process = function () {
            var inb = inputBus(s, 0), mono = mixTo(inb, 1, 'speakers')[0];
            for (var i = 0; i < Q; i++) s.ring[(s.w + i) & 32767] = mono[i];
            s.w = (s.w + Q) & 32767;
            return [inb];
        };
    },
    get_fftSize: function (self, s) { return s.fftSize; },
    set_fftSize: function (self, v, s) {
        var n = ulong(v);
        if (n < 32 || n > 32768 || (n & (n - 1))) throw DE('IndexSizeError', 'The fftSize ' + n + ' is not a power of two in [32, 32768].');
        s.fftSize = n;
    },
    get_frequencyBinCount: function (self, s) { return s.fftSize / 2; },
    get_minDecibels: function (self, s) { return s.minDecibels; },
    set_minDecibels: function (self, v, s) { var x = dbl(v, 'minDecibels'); if (x >= s.maxDecibels) throw DE('IndexSizeError', 'minDecibels is not less than maxDecibels.'); s.minDecibels = x; },
    get_maxDecibels: function (self, s) { return s.maxDecibels; },
    set_maxDecibels: function (self, v, s) { var x = dbl(v, 'maxDecibels'); if (x <= s.minDecibels) throw DE('IndexSizeError', 'maxDecibels is not more than minDecibels.'); s.maxDecibels = x; },
    get_smoothingTimeConstant: function (self, s) { return s.smoothing; },
    set_smoothingTimeConstant: function (self, v, s) { var x = dbl(v, 'smoothingTimeConstant'); if (x < 0 || x > 1) throw DE('IndexSizeError', 'smoothingTimeConstant is outside [0, 1].'); s.smoothing = x; },
    getFloatTimeDomainData: function (self, a, s) { tdData(s, a[0], Float32Array, function (x) { return x; }); },
    getByteTimeDomainData: function (self, a, s) { tdData(s, a[0], Uint8Array, function (x) { var b = Math.floor(128 * (x + 1)); return b < 0 ? 0 : b > 255 ? 255 : b; }); },
    getFloatFrequencyData: function (self, a, s) {
        var arr = a[0];
        if (!(arr instanceof Float32Array)) throw TE("Failed to execute 'getFloatFrequencyData': parameter 1 is not of type 'Float32Array'.");
        var m = mags(s), n = Math.min(arr.length, m.length);
        for (var i = 0; i < n; i++) arr[i] = m[i] === 0 ? -Infinity : 20 * Math.log10(m[i]);
    },
    getByteFrequencyData: function (self, a, s) {
        var arr = a[0];
        if (!(arr instanceof Uint8Array)) throw TE("Failed to execute 'getByteFrequencyData': parameter 1 is not of type 'Uint8Array'.");
        var m = mags(s), n = Math.min(arr.length, m.length), range = s.maxDecibels - s.minDecibels;
        for (var i = 0; i < n; i++) {
            var db = m[i] === 0 ? -Infinity : 20 * Math.log10(m[i]);
            var b = Math.floor(255 / range * (db - s.minDecibels));
            arr[i] = b < 0 ? 0 : b > 255 ? 255 : b;
        }
    }
};
function tdData(s, arr, T, f) {
    if (!(arr instanceof T)) throw TE('The array is not of type ' + T.name + '.');
    var n = Math.min(arr.length, s.fftSize);
    for (var i = 0; i < n; i++) arr[i] = f(s.ring[(s.w - s.fftSize + i + 65536) & 32767]);
}
/* (the smoothed magnitudes: computed once per render quantum, Web Audio 1.8.6) */
function mags(s) {
    var frame = s.ctx.frame;
    if (s.mags && s.lastFrame === frame && s.mags.length === s.fftSize / 2) return s.mags;
    var N = s.fftSize, re = new Float64Array(N), im = new Float64Array(N);
    for (var i = 0; i < N; i++) {
        var x = s.ring[(s.w - N + i + 65536) & 32767];
        var w = 0.42 - 0.5 * Math.cos(2 * Math.PI * i / N) + 0.08 * Math.cos(4 * Math.PI * i / N);
        re[i] = x * w;
    }
    fft(re, im);
    var half = N / 2, out = new Float32Array(half), prev = s.prev, tau = s.smoothing;
    if (!s.mags || s.mags.length !== half) prev.fill(0);
    for (var k = 0; k < half; k++) {
        var mag = Math.sqrt(re[k] * re[k] + im[k] * im[k]) / N;
        var v = tau * prev[k] + (1 - tau) * mag;
        if (!isFinite(v)) v = 0;
        prev[k] = v; out[k] = v;
    }
    s.mags = out; s.lastFrame = frame;
    return out;
}

/* ---- ScriptProcessorNode ---- */
impl.ScriptProcessorNode = { get_bufferSize: function (self, s) { return s.bufferSize; } };
function scriptProcess(s) {
    var inb = inputBus(s, 0), nIn = s.inCh || 1, nOut = s.outCh || 1, bs = s.bufferSize;
    if (!s.inAcc) { s.inAcc = silence.call(null, 0); s.inAcc = []; for (var c = 0; c < nIn; c++) s.inAcc.push(new Float32Array(bs)); s.outCur = null; s.pos = 0; }
    var m = mixTo(inb, nIn, s.channelInterpretation);
    for (var c2 = 0; c2 < nIn; c2++) s.inAcc[c2].set(m[c2], s.pos);
    var out = silence(nOut);
    if (s.outCur) for (var c3 = 0; c3 < nOut; c3++) out[c3].set(s.outCur[c3].subarray(s.pos, s.pos + Q));
    s.pos += Q;
    if (s.pos >= bs) {
        s.pos = 0;
        var ctx = s.ctx, inBuf = newBuffer(nIn, bs, ctx.sampleRate), outBuf = newBuffer(nOut, bs, ctx.sampleRate);
        for (var c4 = 0; c4 < nIn; c4++) R.slots(inBuf).ch[c4].set(s.inAcc[c4]);
        var t = (ctx.frame + Q) / ctx.sampleRate;
        try {
            var E = global.AudioProcessingEvent;
            s.self.dispatchEvent(new E('audioprocess', { playbackTime: t, inputBuffer: inBuf, outputBuffer: outBuf }));
        } catch (e) { if (global.reportError) global.reportError(e); }
        s.outCur = R.slots(outBuf).ch;
    }
    return [out];
}

/* ---- media nodes: silent ---- */
impl.MediaElementAudioSourceNode = {
    construct: function (self, a, s) {
        var c = ctxOf(a[0], "Failed to construct 'MediaElementAudioSourceNode'");
        var o = a[1];
        if (!isObj(o) || !(global.HTMLMediaElement && o.mediaElement instanceof global.HTMLMediaElement)) throw TE("Failed to construct 'MediaElementAudioSourceNode': mediaElement is not an HTMLMediaElement.");
        if (c.offline) throw TE("Failed to construct 'MediaElementAudioSourceNode': the context is not an AudioContext.");
        initNode(self, c, { inputs: 0, outputs: 1, channelCount: 2, mode: 'max', interp: 'speakers', kind: 'mediaelement' });
        s.mediaElement = o.mediaElement;
        s.process = function () { return [silence(1)]; };
    },
    get_mediaElement: function (self, s) { return s.mediaElement; }
};
impl.MediaStreamAudioDestinationNode = {
    construct: function (self, a, s) {
        var c = ctxOf(a[0], "Failed to construct 'MediaStreamAudioDestinationNode'"), o = opt(a[1], "Failed to construct 'MediaStreamAudioDestinationNode'");
        if (c.offline) throw TE("Failed to construct 'MediaStreamAudioDestinationNode': the context is not an AudioContext.");
        initNode(self, c, { inputs: 1, outputs: 0, channelCount: 2, mode: 'explicit', interp: 'speakers', kind: 'msdest' });
        applyNodeOptions(s, o, 'MediaStreamAudioDestinationNode');
        s.stream = typeof global.MediaStream === 'function' ? (function () { try { var MS = global.MediaStream; return new MS(typeof global.__cyberNewTrack === 'function' ? [global.__cyberNewTrack('audio', 'MediaStreamAudioDestinationNode')] : []); } catch (e) { return null; } })() : null;
        s.alwaysRun = true;
        /* (what it renders: its track's audio, mixed to one channel, for the contexts its stream feeds; webrtc_impl3.js
         * keeps the feed on the track and its clones) */
        var feed = { rate: c.sampleRate, ring: new Float32Array(FEED_N), w: 0, wall: 0 };
        s.feed = feed;
        if (s.stream && typeof global.__cyberTrackFeed === 'function') s.stream.getAudioTracks().forEach(function (t) { global.__cyberTrackFeed(t, feed); });
        s.process = function () {
            var b = inputBus(s, 0), n = b.length;
            for (var i = 0; i < Q; i++) {
                var v = 0;
                for (var ch = 0; ch < n; ch++) v += b[ch][i];
                feed.ring[(feed.w + i) & (FEED_N - 1)] = n ? v / n : 0;
            }
            feed.w += Q; feed.wall = Date.now();
            return [];
        };
    },
    get_stream: function (self, s) { return s.stream; }
};
['MediaStreamAudioSourceNode', 'MediaStreamTrackAudioSourceNode'].forEach(function (n) {
    impl[n] = {
        construct: function (self, a, s) {
            var c = ctxOf(a[0], "Failed to construct '" + n + "'");
            if (!isObj(a[1])) throw TE("Failed to construct '" + n + "': 2 arguments required.");
            var st = n === 'MediaStreamAudioSourceNode' ? a[1].mediaStream : a[1].mediaStreamTrack;
            if (!isObj(st)) throw TE("Failed to construct '" + n + "': the media stream is missing.");
            if (c.offline) throw TE("Failed to construct '" + n + "': the context is not an AudioContext.");
            initNode(self, c, { inputs: 0, outputs: 1, channelCount: 2, mode: 'max', interp: 'speakers', kind: 'mediastream' });
            s.mediaStream = st;
            /* (its track: a MediaStream's first audio track by id, Web Audio 1.21) */
            var tr = st;
            if (n === 'MediaStreamAudioSourceNode') {
                var at = typeof st.getAudioTracks === 'function' ? st.getAudioTracks().slice() : [];
                if (!at.length) throw DE('InvalidStateError', "Failed to construct 'MediaStreamAudioSourceNode': MediaStream has no audio track");
                at.sort(function (x, y) { return x.id < y.id ? -1 : x.id > y.id ? 1 : 0; });
                tr = at[0];
            } else if (st.kind !== 'audio') throw DE('InvalidStateError', "Failed to construct 'MediaStreamTrackAudioSourceNode': the track is not an audio track");
            s.track = tr;
            /* (the track's audio, resampled to this context's rate; silence when the track is disabled or ended, or what
             * feeds it has stopped rendering) */
            s.process = function () {
                var out = new Float32Array(Q);
                var info = typeof global.__cyberTrackFeed === 'function' ? global.__cyberTrackFeed(s.track) : null;
                var f = info && info.feed;
                if (!f || !info.live || !info.enabled || !f.w || Date.now() - f.wall > 250) { s.rpos = undefined; return [[out]]; }
                var ratio = f.rate / c.sampleRate, need = Q * ratio;
                if (s.rpos === undefined || s.rpos + need > f.w || f.w - s.rpos > FEED_N / 2) s.rpos = Math.max(0, f.w - need);
                for (var i = 0; i < Q; i++) out[i] = f.ring[Math.floor(s.rpos + i * ratio) & (FEED_N - 1)];
                s.rpos += need;
                return [[out]];
            };
        },
        get_mediaStream: function (self, s) { return s.mediaStream; }
    };
});

/* ================================================================ AudioWorklet */
impl.AudioWorklet = {
    addModule: function (self, a, s) {
        var ctx = s.ctx, url;
        try { url = new global.URL(String(a[0]), global.document ? global.document.baseURI : global.location.href).href; }
        catch (e) { return Promise.reject(DE('SyntaxError', 'The module URL is invalid.')); }
        /* (a worklet module's request: destination audioworklet, cors, same-origin credentials) */
        var init = { mode: 'cors', credentials: 'same-origin' };
        init[Symbol.for('cyber.destination')] = 'audioworklet';
        var get = function (u) {
            return global.fetch(u, init).then(function (r) {
                if (!r.ok) { var he = DE('AbortError', 'The module could not be fetched.'); he.__httpStatus = r.status; throw he; }
                return r.text();
            }, function () { throw DE('AbortError', 'The module could not be fetched.'); });
        };
        /* (its module graph: each import fetched as the module's is, those first, each once) */
        var seen = Object.create(null), order = [];
        var graph = function (u, text) {
            seen[u] = true;
            var re = /^\s*import\s+(?:[^'";]*?\s+from\s+)?['"]([^'"]+)['"]/mg, m, deps = [];
            while ((m = re.exec(String(text)))) {
                var abs;
                try { abs = new global.URL(m[1], u).href; } catch (e) { return Promise.reject(DE('AbortError', 'A module specifier is invalid.')); }
                if (!seen[abs]) deps.push(abs);
            }
            return deps.reduce(function (p, d) {
                /* (an import that cannot be fetched: left out, the module still run; its referrer here is the document's, not the importer's) */
                return p.then(function () { if (seen[d]) return; seen[d] = true; return get(d).then(function (t) { return graph(d, t); }, function (e) { if (!(e && e.__httpStatus)) throw e; }); });
            }, Promise.resolve()).then(function () { order.push([u, text]); });
        };
        /* (the worklet's module map: a module fetched and run once, a later addModule of it waits for that one) */
        var mm = ctx.moduleMap || (ctx.moduleMap = Object.create(null));
        if (mm[url]) return mm[url].then(function () { return undefined; });
        var run = get(url).then(function (text) { return graph(url, text); }).then(function () {
            order.forEach(function (m) { if (!mm['ran:' + m[0]]) { mm['ran:' + m[0]] = true; runWorkletModule(ctx, m[1], m[0]); } });
        });
        mm[url] = run;
        run.then(null, function () { if (mm[url] === run) delete mm[url]; });
        return run;
    }
};
/* (the worklet's own port, the global scope's port its other end: AudioWorklet.port) */
function workletChannel(ctx) {
    if (!ctx.wchan && global.MessageChannel) ctx.wchan = new global.MessageChannel();
    return ctx.wchan || null;
}
impl.AudioWorklet.get_port = function (self, s) { var ch = workletChannel(s.ctx); return ch ? ch.port1 : null; };
var AudioWorkletProcessorBase = null;
function workletScope(ctx) {
    if (ctx.wscope) return ctx.wscope;
    var registerProcessor = function (name, C) {
        name = String(name);
        if (!name) throw DE('NotSupportedError', 'The processor name is empty.');
        if (ctx.processors[name]) throw DE('NotSupportedError', "A processor named '" + name + "' is already registered.");
        if (typeof C !== 'function' || !C.prototype) throw TE('The processor constructor is not a constructor.');
        var desc = C.parameterDescriptors, list = [];
        if (desc !== undefined) {
            Array.from(desc).forEach(function (d) {
                var nm = String(d.name);
                if (list.some(function (x) { return x.name === nm; })) throw DE('NotSupportedError', 'A parameter name is duplicated.');
                var def = d.defaultValue === undefined ? 0 : Number(d.defaultValue), mn = d.minValue === undefined ? -FLT_MAX : Number(d.minValue), mx = d.maxValue === undefined ? FLT_MAX : Number(d.maxValue);
                if (!(mn <= def && def <= mx)) throw DE('InvalidStateError', "A parameter's default value is outside its range.");
                list.push({ name: nm, defaultValue: def, minValue: mn, maxValue: mx, automationRate: d.automationRate === undefined ? 'a-rate' : String(d.automationRate) });
            });
        }
        ctx.processors[name] = { C: C, params: list };
    };
    var Base = function AudioWorkletProcessor() {
        var init = ctx.pendingInit;
        if (!init) throw TE("Failed to construct 'AudioWorkletProcessor': Illegal constructor");
        ctx.pendingInit = null;
        Object.defineProperty(this, 'port', { value: init.port, configurable: true, enumerable: true });
    };
    var scope = {
        registerProcessor: registerProcessor, AudioWorkletProcessor: Base,
        get port() { var ch = workletChannel(ctx); return ch ? ch.port2 : null; },
        get sampleRate() { return ctx.sampleRate; }, get currentFrame() { return ctx.frame; }, get currentTime() { return ctx.frame / ctx.sampleRate; },
        console: global.console, Math: Math
    };
    ctx.wscope = scope;
    return scope;
}
function runWorkletModule(ctx, text, url) {
    var scope = workletScope(ctx);
    /* (a module's own syntax: its imports and exports dropped, the rest run in the scope) */
    var src = String(text).replace(/^\s*import\s[^;]*;?/mg, '').replace(/^\s*export\s+(default\s+)?/mg, '');
    /* (the engine's own compile of a module the page's policy let load: not the page's eval, CSP unsafe-eval) */
    var code = '(function (scope) { with (scope) { return function () { ' + src + '\n}; } })';
    var f = typeof global.__cyberTrustedEval === 'function' ? global.__cyberTrustedEval(code) : (0, eval)(code);
    f(scope).call(scope);
    void url;
}
/* (a processor's error: its message, the error, and where it was, from its stack) */
function procErrInit(e) {
    var o = { message: e && e.message !== undefined ? String(e.message) : String(e), error: e, filename: '', lineno: 1, colno: 1 };
    try {
        var m = /([a-zA-Z][a-zA-Z0-9+.-]*:\/\/[^\s()]*?):(\d+):(\d+)/.exec(String(e && e.stack || ''));
        if (m) { o.filename = m[1]; o.lineno = +m[2]; o.colno = +m[3]; }
    } catch (x) { }
    return o;
}
impl.AudioWorkletNode = {
    construct: function (self, a, s) {
        var c = ctxOf(a[0], "Failed to construct 'AudioWorkletNode'"), name = String(a[1]), o = opt(a[2], "Failed to construct 'AudioWorkletNode'");
        var def = c.processors[name];
        if (!def) throw DE('InvalidStateError', "No processor named '" + name + "' is registered.");
        var ni = o.numberOfInputs === undefined ? 1 : ulong(o.numberOfInputs), no = o.numberOfOutputs === undefined ? 1 : ulong(o.numberOfOutputs);
        if (ni === 0 && no === 0) throw DE('NotSupportedError', 'Both numberOfInputs and numberOfOutputs are 0.');
        var occ = o.outputChannelCount !== undefined ? Array.from(o.outputChannelCount).map(ulong) : null;
        if (occ) {
            if (occ.some(function (x) { return x === 0 || x > 32; })) throw DE('NotSupportedError', 'An output channel count is outside [1, 32].');
            if (occ.length !== no) throw DE('IndexSizeError', 'outputChannelCount does not have numberOfOutputs entries.');
        }
        initNode(self, c, { inputs: ni, outputs: no, channelCount: 2, mode: 'max', interp: 'speakers', kind: 'worklet' });
        applyNodeOptions(s, o, 'AudioWorkletNode');
        s.alwaysRun = true;
        var map = new Map();
        def.params.forEach(function (d) {
            var p = newParam(c, s, d.name, d.defaultValue, d.minValue, d.maxValue, d.automationRate);
            if (o.parameterData && o.parameterData[d.name] !== undefined) { slots(p).v = slots(p).base = Math.fround(Number(o.parameterData[d.name])); }
            map.set(d.name, p);
        });
        s.paramMap = R.create('AudioParamMap', { map: map });
        var chan = new global.MessageChannel();
        s.port = chan.port1;
        c.pendingInit = { port: chan.port2 };
        var proc;
        try {
            proc = new def.C(o.processorOptions === undefined ? {} : o.processorOptions);
        } catch (e) {
            c.pendingInit = null;
            global.setTimeout(function () { try { self.dispatchEvent(new global.ErrorEvent('processorerror', procErrInit(e))); } catch (x) { } }, 0);
            proc = null;
        }
        c.pendingInit = null;
        s.proc = proc; s.alive = !!proc; s.occ = occ;
        s.process = function () {
            var inputs = [], i;
            for (i = 0; i < ni; i++) {
                var conns = s.ins[i];
                if (!conns.length) inputs.push([]);
                else inputs.push(inputBus(s, i));
            }
            var params = {};
            map.forEach(function (p, k) { var v = paramValues(slots(p), Q); params[k] = typeof v === 'number' ? new Float32Array([v]) : v; });
            var outs = [];
            for (i = 0; i < no; i++) {
                var n = occ ? occ[i] : (ni === 1 && no === 1 && inputs[0].length ? inputs[0].length : 1);
                outs.push(silence(n));
            }
            if (s.alive && s.proc) {
                try {
                    var keep = s.proc.process(inputs, outs, params);
                    if (!keep && !s.ins.some(function (x) { return x.length; })) s.alive = false;
                } catch (e) {
                    s.alive = false;
                    global.setTimeout(function () { try { self.dispatchEvent(new global.ErrorEvent('processorerror', procErrInit(e))); } catch (x) { } }, 0);
                }
            }
            return outs;
        };
    },
    get_parameters: function (self, s) { return s.paramMap; },
    get_port: function (self, s) { return s.port; }
};
impl.AudioParamMap = {};
['get', 'has', 'forEach', 'keys', 'values', 'entries'].forEach(function (k) {
    impl.AudioParamMap[k] = function (self, a, s) { return k === 'forEach' ? s.map.forEach(function (v, key) { a[0].call(a[1], v, key, self); }) : s.map[k].apply(s.map, a); };
});

/* ================================================================ decoding (WAV only) */
function decodeWav(b, rate) {
    var str = function (o, n) { var s = ''; for (var i = 0; i < n; i++) s += String.fromCharCode(b[o + i]); return s; };
    if (b.length < 44 || str(0, 4) !== 'RIFF' || str(8, 4) !== 'WAVE') return null;
    var dv = new DataView(b.buffer, b.byteOffset, b.byteLength), p = 12, fmt = null, data = null;
    while (p + 8 <= b.length) {
        var id = str(p, 4), sz = dv.getUint32(p + 4, true);
        if (id === 'fmt ') fmt = { format: dv.getUint16(p + 8, true), ch: dv.getUint16(p + 10, true), rate: dv.getUint32(p + 12, true), bits: dv.getUint16(p + 22, true) };
        else if (id === 'data') data = { off: p + 8, size: Math.min(sz, b.length - p - 8) };
        p += 8 + sz + (sz & 1);
    }
    if (!fmt || !data || !fmt.ch) return null;
    var bps = fmt.bits / 8, frames = Math.floor(data.size / (bps * fmt.ch));
    if (!frames) return null;
    var srcRate = fmt.rate, outLen = Math.round(frames * rate / srcRate);
    var buf = newBuffer(fmt.ch, Math.max(1, outLen), rate), bs = R.slots(buf);
    for (var c = 0; c < fmt.ch; c++) {
        var src = new Float32Array(frames);
        for (var i = 0; i < frames; i++) {
            var o = data.off + (i * fmt.ch + c) * bps, v;
            if (fmt.format === 3 && fmt.bits === 32) v = dv.getFloat32(o, true);
            else if (fmt.bits === 16) v = dv.getInt16(o, true) / 32768;
            else if (fmt.bits === 8) v = (b[o] - 128) / 128;
            else if (fmt.bits === 24) { var x = b[o] | (b[o + 1] << 8) | (b[o + 2] << 16); if (x & 0x800000) x -= 0x1000000; v = x / 8388608; }
            else if (fmt.bits === 32) v = dv.getInt32(o, true) / 2147483648;
            else return null;
            src[i] = v;
        }
        var dst = bs.ch[c];
        if (srcRate === rate) dst.set(src.subarray(0, dst.length));
        else for (var j = 0; j < dst.length; j++) { var t = j * srcRate / rate, k = Math.floor(t), f = t - k; dst[j] = (src[k] || 0) + ((src[k + 1] || 0) - (src[k] || 0)) * f; }
    }
    return buf;
}

/* ================================================================ install */
/* (the engine's old stand-ins go first) */
try { if (global.AudioContext && !global.AudioBuffer) { delete global.AudioContext; delete global.webkitAudioContext; } } catch (e) { }
R = __cyberIdlInstall(global, impl);
/* (the ScriptProcessorNode's process, bound at creation) */
(function () {
    var mk = impl.BaseAudioContext.createScriptProcessor;
    var wrap = function (self, a, s) { var n = mk(self, a, s); var ns = slots(n); ns.alwaysRun = true; ns.process = function () { return scriptProcess(ns); }; return n; };
    if (R.made.BaseAudioContext) {
        ['BaseAudioContext', 'AudioContext', 'OfflineAudioContext'].forEach(function (k) { if (impl[k]) impl[k].createScriptProcessor = wrap; });
    }
})();
/* (AudioParamMap: a readonly maplike) */
if (R.made.AudioParamMap) (function () {
    var P = R.made.AudioParamMap.prototype, m = function (o) { var s = R.slots(o); if (!s || !s.map) throw TE('Illegal invocation'); return s.map; };
    var def = function (k, f, len) { Object.defineProperty(f, 'name', { value: k }); Object.defineProperty(f, 'length', { value: len }); Object.defineProperty(P, k, { value: f, writable: true, enumerable: true, configurable: true }); };
    def('get', function (k) { return m(this).get(String(k)); }, 1);
    def('has', function (k) { return m(this).has(String(k)); }, 1);
    def('keys', function () { return m(this).keys(); }, 0);
    def('values', function () { return m(this).values(); }, 0);
    def('entries', function () { return m(this).entries(); }, 0);
    def('forEach', function (cb, thisArg) { var self = this; m(this).forEach(function (v, k) { cb.call(thisArg, v, k, self); }); }, 1);
    Object.defineProperty(P, Symbol.iterator, { value: P.entries, writable: true, configurable: true });
    var sg = function () { return m(this).size; };
    Object.defineProperty(sg, 'name', { value: 'get size' });
    Object.defineProperty(P, 'size', { get: sg, enumerable: true, configurable: true });
})();
/* (webkit-prefixed names: aliases, as browsers have) */
/* (none: webaudio/historical.html) */
/* (Worklet: AudioWorklet's parent interface, its addModule the audio worklet's own) */
if (R.made.AudioWorklet) (function () {
    var AW = R.made.AudioWorklet, P = AW.prototype;
    var W = global.Worklet;
    if (typeof W !== 'function') {
        W = function Worklet() { throw TE("Failed to construct 'Worklet': Illegal constructor"); };
        Object.defineProperty(W.prototype, Symbol.toStringTag, { value: 'Worklet', configurable: true });
        Object.defineProperty(W, 'prototype', { writable: false, enumerable: false, configurable: false });
        Object.defineProperty(global, 'Worklet', { value: W, writable: true, configurable: true });
        if (global.__cyberSecureOnly) global.__cyberSecureOnly.push('Worklet');
    }
    if (Object.getPrototypeOf(P) !== W.prototype) { try { Object.setPrototypeOf(P, W.prototype); Object.setPrototypeOf(AW, W); } catch (e) { } }
    if (!('addModule' in W.prototype)) {
        var f = function addModule(moduleURL, options) {
            if (!R.has(this)) return Promise.reject(TE('Illegal invocation'));
            if (arguments.length < 1) return Promise.reject(TE("Failed to execute 'addModule' on 'Worklet': 1 argument required, but only 0 present."));
            try { return impl.AudioWorklet.addModule(this, [moduleURL, options], R.slots(this)); } catch (e) { return Promise.reject(e); }
        };
        Object.defineProperty(f, 'length', { value: 1 });
        Object.defineProperty(W.prototype, 'addModule', { value: f, writable: true, enumerable: true, configurable: true });
    }
})();
