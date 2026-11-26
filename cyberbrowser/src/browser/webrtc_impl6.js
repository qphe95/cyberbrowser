/* ---- MediaStream Insertable Streams in a window: Chromium's MediaStreamTrackGenerator and MediaStreamTrackProcessor
 * (the legacy breakout box) and the tentative window VideoTrackGenerator.  A generator's video track shows the frames
 * written to it on a canvas of its own (slots.canvas, so a video element playing it and __cyberTrackCanvas see them);
 * a processor reads a generator's frames as they are written, another video track's from the canvas it shows, an audio
 * track's as silence. ---- */
(function () {
    if (typeof global.importScripts === 'function' || !global.document) return;
    var MST = global.MediaStreamTrack;
    if (typeof MST !== 'function' || typeof global.WritableStream !== 'function' || typeof global.ReadableStream !== 'function') return;
    var tagOf = function (o) { return Object.prototype.toString.call(o); };
    var nowUs = function () { return Math.round((global.performance ? global.performance.now() : Date.now()) * 1000); };
    var WRITABLE = new WeakMap();
    /* (the sink of a generator's track: frames of its kind, shown and passed on, then closed) */
    var makeSink = function (t, kind) {
        var s = slots(t);
        s.genListeners = [];
        if (kind === 'video') {
            var cv = global.document.createElement('canvas');
            cv.width = 1; cv.height = 1;
            s.canvas = cv;
        }
        return new global.WritableStream({
            write: function (frame) {
                if (tagOf(frame) !== (kind === 'video' ? '[object VideoFrame]' : '[object AudioData]'))
                    throw new TypeError("Failed to write to the generator: a " + (kind === 'video' ? 'VideoFrame' : 'AudioData') + ' is expected.');
                if (s.readyState === 'ended') { try { frame.close(); } catch (e) { } throw new global.DOMException('The track has ended.', 'InvalidStateError'); }
                if (kind === 'video') {
                    var w = frame.displayWidth, h = frame.displayHeight;
                    if (s.canvas.width !== w) s.canvas.width = w;
                    if (s.canvas.height !== h) s.canvas.height = h;
                    try { s.canvas.getContext('2d').drawImage(frame, 0, 0, w, h); } catch (e) { }
                    s.settings.width = w; s.settings.height = h; s.settings.aspectRatio = h ? w / h : 0;
                }
                s.genListeners.slice().forEach(function (l) { try { l(frame.clone()); } catch (e) { } });
                frame.close();
            },
            close: function () { s.readyState = 'ended'; }
        });
    };
    var defGetter = function (P, name, f) {
        Object.defineProperty(P, name, { configurable: true, enumerable: true, get: Object.defineProperty(function () { return f(this); }, 'name', { value: 'get ' + name }) });
    };
    /* MediaStreamTrackGenerator({kind}): a MediaStreamTrack with a writable */
    if (typeof global.MediaStreamTrackGenerator !== 'function') {
        var MSTG = function MediaStreamTrackGenerator(init) {
            if (!new.target) throw new TypeError("Failed to construct 'MediaStreamTrackGenerator': Please use the 'new' operator");
            var kind = typeof init === 'string' ? init : init && typeof init === 'object' ? init.kind : undefined;
            if (kind !== 'audio' && kind !== 'video') throw new TypeError("Failed to construct 'MediaStreamTrackGenerator': The kind must be 'audio' or 'video'.");
            var t = newTrack(kind, { label: '' });
            Object.setPrototypeOf(t, new.target.prototype);
            WRITABLE.set(t, makeSink(t, kind));
            return t;
        };
        MSTG.prototype = Object.create(MST.prototype, { constructor: { value: MSTG, writable: true, configurable: true } });
        Object.setPrototypeOf(MSTG, MST);
        Object.defineProperty(MSTG.prototype, Symbol.toStringTag, { value: 'MediaStreamTrackGenerator', configurable: true });
        defGetter(MSTG.prototype, 'writable', function (o) { var w = WRITABLE.get(o); if (!w) throw new TypeError('Illegal invocation'); return w; });
        Object.defineProperty(global, 'MediaStreamTrackGenerator', { value: MSTG, writable: true, configurable: true });
    }
    /* VideoTrackGenerator(): its track, writable and muted */
    if (typeof global.VideoTrackGenerator !== 'function') {
        var VTG_S = new WeakMap();
        var VTG = function VideoTrackGenerator() {
            if (!new.target) throw new TypeError("Failed to construct 'VideoTrackGenerator': Please use the 'new' operator");
            var t = newTrack('video', { label: '' });
            VTG_S.set(this, { track: t, writable: makeSink(t, 'video'), muted: false });
        };
        var vs = function (o) { var s = VTG_S.get(o); if (!s) throw new TypeError('Illegal invocation'); return s; };
        defGetter(VTG.prototype, 'writable', function (o) { return vs(o).writable; });
        defGetter(VTG.prototype, 'track', function (o) { return vs(o).track; });
        Object.defineProperty(VTG.prototype, 'muted', { configurable: true, enumerable: true,
            get: function () { return vs(this).muted; },
            set: function (v) {
                var s = vs(this), m = !!v;
                if (m === s.muted) return;
                s.muted = m;
                var ts = slots(s.track);
                ts.muted = m;
                global.setTimeout(function () { s.track.dispatchEvent(new global.Event(m ? 'mute' : 'unmute')); }, 0);
            } });
        Object.defineProperty(VTG.prototype, Symbol.toStringTag, { value: 'VideoTrackGenerator', configurable: true });
        Object.defineProperty(global, 'VideoTrackGenerator', { value: VTG, writable: true, configurable: true });
    }
    /* MediaStreamTrackProcessor(track | {track, maxBufferSize}): a readable of the track's frames */
    if (typeof global.MediaStreamTrackProcessor !== 'function') {
        var MP_S = new WeakMap();
        var MSTPr = function MediaStreamTrackProcessor(init) {
            if (!new.target) throw new TypeError("Failed to construct 'MediaStreamTrackProcessor': Please use the 'new' operator");
            var t = init instanceof MST ? init : init && typeof init === 'object' ? init.track : undefined;
            if (!(t instanceof MST)) throw new TypeError("Failed to construct 'MediaStreamTrackProcessor': The track is not a MediaStreamTrack.");
            if (t.readyState === 'ended') throw new TypeError("Failed to construct 'MediaStreamTrackProcessor': The track has ended.");
            var ts = slots(t), kind = t.kind, queue = [], waiting = null, total = 0;
            var listener = null;
            if (ts.genListeners) {
                listener = function (f) { total++; if (waiting) { var w = waiting; waiting = null; w(f); } else queue.push(f); };
                ts.genListeners.push(listener);
            }
            var frameOfTrack = function () {
                if (kind === 'audio') {
                    var n = 480;
                    return new global.AudioData({ format: 'f32-planar', sampleRate: 48000, numberOfFrames: n, numberOfChannels: 1, timestamp: nowUs(), data: new Float32Array(n) });
                }
                var cv = typeof global.__cyberTrackCanvas === 'function' ? global.__cyberTrackCanvas(t) : null;
                if (!cv) {
                    cv = global.document.createElement('canvas');
                    var st = t.getSettings();
                    cv.width = st.width || 640; cv.height = st.height || 480;
                }
                return new global.VideoFrame(cv, { timestamp: nowUs() });
            };
            var readable = new global.ReadableStream({
                pull: function (c) {
                    if (t.readyState === 'ended') { try { c.close(); } catch (e) { } return; }
                    if (listener) {
                        if (queue.length) { c.enqueue(queue.shift()); return; }
                        return new Promise(function (res) { waiting = function (f) { c.enqueue(f); res(); }; });
                    }
                    return new Promise(function (res) {
                        global.setTimeout(function () {
                            if (t.readyState === 'ended') { try { c.close(); } catch (e) { } res(); return; }
                            total++;
                            try { c.enqueue(frameOfTrack()); } catch (e) { }
                            res();
                        }, kind === 'audio' ? 10 : 33);
                    });
                },
                cancel: function () { if (listener) { var i = ts.genListeners.indexOf(listener); if (i >= 0) ts.genListeners.splice(i, 1); } }
            }, { highWaterMark: 0 });
            MP_S.set(this, { readable: readable, total: function () { return total; } });
        };
        var ps = function (o) { var s = MP_S.get(o); if (!s) throw new TypeError('Illegal invocation'); return s; };
        defGetter(MSTPr.prototype, 'readable', function (o) { return ps(o).readable; });
        defGetter(MSTPr.prototype, 'totalFrames', function (o) { return ps(o).total(); });
        defGetter(MSTPr.prototype, 'discardedFrames', function (o) { ps(o); return 0; });
        Object.defineProperty(MSTPr.prototype, Symbol.toStringTag, { value: 'MediaStreamTrackProcessor', configurable: true });
        Object.defineProperty(global, 'MediaStreamTrackProcessor', { value: MSTPr, writable: true, configurable: true });
    }
})();
