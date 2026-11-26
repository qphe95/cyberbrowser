/* webrtc_impl4.js - MediaStream Recording (interfaces/mediastream-recording.idl): a MediaRecorder over this engine's
 * tracks, which carry no media; what it records is a container header in a Blob of its type, delivered as the spec's
 * events say (start, dataavailable each timeslice and at the end, stop), and an error when the stream's track set changes. */

var REC_CONTAINERS = { 'video/webm': 1, 'audio/webm': 1, 'video/mp4': 1, 'audio/mp4': 1, 'video/x-matroska': 1, 'audio/ogg': 1 };
var REC_CODECS = /^(vp8|vp8\.0|vp9|vp9\.0|vp09(\.\d+)*|av1|av01(\.[0-9a-z]+)*|avc1(\.[0-9a-f]+)?|avc3(\.[0-9a-f]+)?|h264|hvc1(\.[0-9a-z]+)*|hev1(\.[0-9a-z]+)*|opus|vorbis|pcm|mp4a(\.[0-9a-f.]+)?|aac|flac)$/i;
function recTypeSupported(t) {
    t = String(t);
    if (t === '') return true;
    var m = /^\s*([a-z]+\/[a-z0-9.+-]+)\s*(?:;\s*codecs\s*=\s*"?([^"]*)"?\s*)?$/i.exec(t);
    if (!m || !REC_CONTAINERS[m[1].toLowerCase()]) return false;
    var c = m[1].toLowerCase();
    if (m[2] === undefined) return true;
    var codecs = m[2].split(',').map(function (x) { return x.trim(); }).filter(Boolean);
    if (!codecs.length) return false;
    var audioOnly = c.indexOf('audio/') === 0;
    return codecs.every(function (k) {
        /* (a profile after vp8, vp9 or av1: ignored, the codec alone decides) */
        var base = k.split('.')[0];
        if (/^(vp8|vp9|av1)$/i.test(base)) k = base;
        if (!REC_CODECS.test(k)) return false;
        if (audioOnly && !/^(opus|vorbis|pcm|mp4a|aac|flac)/i.test(k)) return false;
        if (c === 'audio/ogg' && !/^(opus|vorbis|flac)$/i.test(k)) return false;
        if (/mp4$/.test(c) && /^(vp8|vorbis)/i.test(k)) return false;
        if (/webm$/.test(c) && /^(avc|h264|hvc|hev|mp4a|aac)/i.test(k)) return false;
        return true;
    });
}
function trusted(target, ev) {
    try {
        if (typeof global.__cyberDispatchTrusted === 'function') global.__cyberDispatchTrusted(target, ev); else target.dispatchEvent(ev);
    } catch (e) { if (global.reportError) global.reportError(e); }
}
function recFire(target, type, init) {
    var ev = type === 'dataavailable' ? new global.BlobEvent(type, init) : type === 'error' ? new global.ErrorEvent(type, init || {}) : new global.Event(type);
    trusted(target, ev);
}
function recTracks(s) { return slots(s.stream) ? slots(s.stream).tracks.slice() : []; }
function recChosenType(s) {
    if (s.mimeType) return s.mimeType;
    var tr = recTracks(s), v = tr.some(function (t) { return slots(t).kind === 'video'; }), a = tr.some(function (t) { return slots(t).kind === 'audio'; });
    return v ? (a ? 'video/webm;codecs=vp8,opus' : 'video/webm;codecs=vp8') : 'audio/webm;codecs=opus';
}
function recBlob(s, first) {
    var head = first ? (/mp4/.test(s.chosen) ? [0, 0, 0, 0x18, 0x66, 0x74, 0x79, 0x70] : [0x1A, 0x45, 0xDF, 0xA3]) : [0x1F, 0x43, 0xB6, 0x75];
    /* (as much as the tracks' bitrates give for the time since the last chunk, a container's header first) */
    var now = Date.now(), since = s.lastData ? now - s.lastData : 0;
    s.lastData = now;
    var tr = typeof recTracks === 'function' ? recTracks(s) : [], bps = 0;
    tr.forEach(function (t) { var ts = slots(t); if (ts && ts.readyState === 'live' && ts.enabled !== false) bps += ts.kind === 'video' ? (s.videoBitsPerSecond || 2500000) : (s.audioBitsPerSecond || 128000); });
    var n = Math.min(262144, Math.round(since / 1000 * bps / 8));
    var b = new Uint8Array(head.length + n);
    b.set(head);
    return new global.Blob([b], { type: s.chosen });
}
function recData(s) {
    var first = !s.sentHeader;
    s.sentHeader = true;
    var now = global.performance ? global.performance.timeOrigin + global.performance.now() : Date.now();
    recFire(s.self, 'dataavailable', { data: recBlob(s, first), timecode: now });
}
function recWatch(s) {
    if (s.state === 'inactive') return;
    var tr = recTracks(s);
    /* (the track set changed: an error, then the recording stops; every track ended: it stops) */
    if (tr.length !== s.trackSet.length || tr.some(function (t, i) { return s.trackSet.indexOf(t) < 0; })) {
        recStop(s, true);
        return;
    }
    if (tr.length && tr.every(function (t) { return slots(t).readyState === 'ended'; })) { recStop(s, false); return; }
    s.watch = global.setTimeout(function () { recWatch(s); }, 30);
}
function recStop(s, err) {
    if (s.state === 'inactive') return;
    s.state = 'inactive';
    if (s.slice) { global.clearInterval(s.slice); s.slice = 0; }
    if (s.watch) { global.clearTimeout(s.watch); s.watch = 0; }
    task(function () {
        if (err) recFire(s.self, 'error', { error: DE('InvalidModificationError', 'The stream\'s track set changed.') });
        recData(s);
        recFire(s.self, 'stop');
        if (!s.mimeTypeGiven) s.chosen = s.mimeType;
    });
}
impl.BlobEvent = {
    construct: function (self, a, s) {
        var o = a[1];
        if (!isObj(o) || o.data === undefined) throw TE("Failed to construct 'BlobEvent': required member data is undefined.");
        if (!(o.data instanceof global.Blob)) throw TE("Failed to construct 'BlobEvent': member data is not of type Blob.");
        s.data = o.data;
        s.timecode = o.timecode === undefined ? 0 : Number(o.timecode);
    }
};
impl.MediaRecorder = {
    construct: function (self, a, s) {
        var st = a[0];
        if (!slots(st) || slots(st).tracks === undefined) throw TE("Failed to construct 'MediaRecorder': parameter 1 is not of type 'MediaStream'.");
        var o = a[1] === undefined || a[1] === null ? {} : a[1];
        if (!isObj(o)) throw TE("Failed to construct 'MediaRecorder': The provided value is not of type 'MediaRecorderOptions'.");
        var mt = o.mimeType === undefined ? '' : String(o.mimeType);
        if (!recTypeSupported(mt)) throw DE('NotSupportedError', "Failed to construct 'MediaRecorder': Unsupported mimeType: " + mt);
        s.self = self; s.stream = st; s.mimeType = mt; s.mimeTypeGiven = mt !== ''; s.state = 'inactive';
        var bps = o.bitsPerSecond !== undefined ? Number(o.bitsPerSecond) >>> 0 : null;
        var vb = o.videoBitsPerSecond !== undefined ? Number(o.videoBitsPerSecond) >>> 0 : null, ab = o.audioBitsPerSecond !== undefined ? Number(o.audioBitsPerSecond) >>> 0 : null;
        if (bps !== null) { if (ab === null) ab = Math.min(Math.max(Math.floor(bps / 10), 8000), 510000); if (vb === null) vb = Math.max(bps - ab, 100000); }
        s.videoBitsPerSecond = vb === null ? 2500000 : Math.max(vb, 100000);
        s.audioBitsPerSecond = ab === null ? 128000 : Math.min(Math.max(ab, 8000), 510000);
        s.audioBitrateMode = o.audioBitrateMode === 'constant' ? 'constant' : 'variable';
    },
    get_mimeType: function (self, s) { return s.mimeType; },
    get_state: function (self, s) { return s.state; },
    get_stream: function (self, s) { return s.stream; },
    get_videoBitsPerSecond: function (self, s) { return s.videoBitsPerSecond; },
    get_audioBitsPerSecond: function (self, s) { return s.audioBitsPerSecond; },
    get_audioBitrateMode: function (self, s) { return s.audioBitrateMode; },
    static_isTypeSupported: function (a) { return recTypeSupported(a[0]); },
    start: function (self, a, s) {
        if (s.state !== 'inactive') throw DE('InvalidStateError', "Failed to execute 'start' on 'MediaRecorder': The MediaRecorder's state is '" + s.state + "'.");
        var tr = recTracks(s);
        if (!tr.length || tr.every(function (t) { return slots(t).readyState === 'ended'; }))
            throw DE('NotSupportedError', "Failed to execute 'start' on 'MediaRecorder': There was an error starting the MediaRecorder.");
        if (s.mimeTypeGiven) {
            var vids = tr.some(function (t) { return slots(t).kind === 'video'; });
            if (/^audio\//i.test(s.mimeType) && vids) throw DE('NotSupportedError', "Failed to execute 'start' on 'MediaRecorder': An audio type can't record video.");
        }
        s.state = 'recording';
        s.trackSet = tr;
        s.sentHeader = false;
        s.lastData = Date.now();
        s.chosen = recChosenType(s);
        s.mimeType = s.chosen;
        var slice = a[0] === undefined ? 0 : Math.max(Number(a[0]) >>> 0, 0);
        /* (a timeslice of 0: as soon as there is data, once; then at stop or requestData) */
        var zero = a[0] !== undefined && !slice;
        task(function () {
            recFire(s.self, 'start');
            if (slice && s.state !== 'inactive') s.slice = global.setInterval(function () { if (s.state === 'recording') recData(s); }, Math.max(slice, 10));
            if (zero && s.state !== 'inactive') global.setTimeout(function () { if (s.state === 'recording') recData(s); }, 100);
        });
        recWatch(s);
    },
    stop: function (self, a, s) { recStop(s, false); },
    pause: function (self, a, s) {
        if (s.state === 'inactive') throw DE('InvalidStateError', "Failed to execute 'pause' on 'MediaRecorder': The MediaRecorder's state is 'inactive'.");
        if (s.state === 'paused') return;
        s.state = 'paused';
        task(function () { recFire(s.self, 'pause'); });
    },
    resume: function (self, a, s) {
        if (s.state === 'inactive') throw DE('InvalidStateError', "Failed to execute 'resume' on 'MediaRecorder': The MediaRecorder's state is 'inactive'.");
        if (s.state === 'recording') return;
        s.state = 'recording';
        task(function () { recFire(s.self, 'resume'); });
    },
    requestData: function (self, a, s) {
        if (s.state === 'inactive') throw DE('InvalidStateError', "Failed to execute 'requestData' on 'MediaRecorder': The MediaRecorder's state is 'inactive'.");
        task(function () { recData(s); });
    }
};
