/*
 * webrtc_impl.js - Media Capture and Streams (fake devices: a camera and a microphone that produce nothing) and
 * WebRTC behind the interfaces tools/idl_gen.js makes of interfaces/{mediacapture-streams,webrtc}.idl.  Peer
 * connections are in-process: an offer and answer are real SDP, ICE and DTLS are simulated, two connections of
 * this heap that exchanged descriptions connect, and their data channels carry messages between them.
 * tools/idl_apis_build.js webrtc makes webrtc.js of it with webrtc_impl2.js.
 */
var TE = function (m) { return new TypeError(m); };
var DE = function (name, m) { return new global.DOMException(m, name); };
var isObj = function (x) { return x !== null && (typeof x === 'object' || typeof x === 'function'); };
var task = function (f) { global.setTimeout(f, 0); };
var R = null;
function slots(o) { return isObj(o) ? R.slots(o) : null; }
function uuid() {
    var h = '0123456789abcdef', s = '';
    for (var i = 0; i < 32; i++) { s += h[Math.floor(Math.random() * 16)]; if (i === 7 || i === 11 || i === 15 || i === 19) s += '-'; }
    return s;
}
function rnd(n, alphabet) {
    var a = alphabet || 'abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+/', s = '';
    for (var i = 0; i < n; i++) s += a[Math.floor(Math.random() * a.length)];
    return s;
}
function fire(target, type, E, init) {
    try {
        var ev = E ? new E(type, init || {}) : new global.Event(type);
        /* (the user agent's events: trusted) */
        if (typeof global.__cyberDispatchTrusted === 'function') global.__cyberDispatchTrusted(target, ev); else target.dispatchEvent(ev);
        return ev;
    } catch (e) { if (global.reportError) global.reportError(e); }
    return null;
}
var impl = {};

/* ================================================================ media capture */
var VIDEO_CAPS = { width: { min: 1, max: 1920 }, height: { min: 1, max: 1080 }, aspectRatio: { min: 1 / 1080, max: 1920 }, frameRate: { min: 1, max: 60 },
                   facingMode: [], resizeMode: ['none', 'crop-and-scale'] };
var AUDIO_CAPS = { sampleRate: { min: 8000, max: 48000 }, sampleSize: { min: 16, max: 16 }, echoCancellation: [true, false], autoGainControl: [true, false],
                   noiseSuppression: [true, false], latency: { min: 0, max: 0.5 }, channelCount: { min: 1, max: 2 } };
var DEVICES = { audio: { id: 'cyber-microphone', group: 'cyber-group-mic', label: 'Fake Microphone' }, video: { id: 'cyber-camera', group: 'cyber-group-cam', label: 'Fake Camera' } };
function newTrack(kind, opts) {
    var t = R.create('MediaStreamTrack', {});
    var s = slots(t);
    s.kind = kind; s.id = uuid(); s.label = opts && opts.label !== undefined ? opts.label : DEVICES[kind].label;
    s.enabled = true; s.muted = !!(opts && opts.muted); s.readyState = 'live'; s.contentHint = '';
    s.remote = !!(opts && opts.remote);
    s.constraints = opts && opts.constraints ? opts.constraints : {};
    s.settings = kind === 'video'
        ? { width: 640, height: 480, aspectRatio: 640 / 480, frameRate: 30, resizeMode: 'none', deviceId: DEVICES.video.id, groupId: DEVICES.video.group }
        : { sampleRate: 48000, sampleSize: 16, echoCancellation: true, autoGainControl: true, noiseSuppression: true, latency: 0.01, channelCount: 1, deviceId: DEVICES.audio.id, groupId: DEVICES.audio.group };
    if (s.remote) { s.settings = {}; s.label = 'remote ' + kind; }
    s.self = t;
    s.acc = 0; s.since = frameTick; s.captureFps = s.settings.frameRate || 30;
    return t;
}
/* (track.stats, mediacapture-extensions: the fake source's frames counted on a clock that moves once per run of
 * script that looks at them (a microtask checkpoint after) -- none move within one; a track counts while enabled and
 * live, a clone from zero; frames its frame rate leaves out of the source's: discarded) */
var frameTick = 0, tickSeen = false;
function tickNow() {
    if (!tickSeen) {
        tickSeen = true;
        frameTick++;
        Promise.resolve().then(function () { tickSeen = false; });
    }
    return frameTick;
}
function trackFrames(s) {
    var now = tickNow();
    return s.acc + (s.enabled && s.readyState === 'live' ? now - s.since : 0);
}
function trackStats(s) {
    if (s.remote || s.canvas || s.display === undefined && !s.settings.deviceId) return null;
    if (s.statsObj) return s.statsObj;
    var o = Object.create(Object.prototype), video = s.kind === 'video';
    var def = function (k, f) { Object.defineProperty(o, k, { get: f, enumerable: true, configurable: true }); };
    if (video) {
        var parts = function () {
            var n = trackFrames(s), r = Math.min(1, (s.settings.frameRate || s.captureFps) / s.captureFps), d = Math.floor(n * r);
            return { deliveredFrames: d, discardedFrames: n - d, totalFrames: n };
        };
        def('deliveredFrames', function () { return parts().deliveredFrames; });
        def('discardedFrames', function () { return parts().discardedFrames; });
        def('totalFrames', function () { return parts().totalFrames; });
        Object.defineProperty(o, 'toJSON', { value: function () { return parts(); }, enumerable: true, configurable: true, writable: true });
    } else {
        var au = function () {
            var n = trackFrames(s);
            return { deliveredFrames: n * 480, deliveredFramesDuration: n * 10, totalFrames: n * 480, totalFramesDuration: n * 10,
                     latency: 10, averageLatency: 10, minimumLatency: 10, maximumLatency: 10 };
        };
        ['deliveredFrames', 'deliveredFramesDuration', 'totalFrames', 'totalFramesDuration', 'latency', 'averageLatency', 'minimumLatency', 'maximumLatency']
            .forEach(function (k) { def(k, function () { return au()[k]; }); });
        Object.defineProperty(o, 'resetLatency', { value: function resetLatency() { }, enumerable: true, configurable: true, writable: true });
        Object.defineProperty(o, 'toJSON', { value: function () { return au(); }, enumerable: true, configurable: true, writable: true });
    }
    s.statsObj = o;
    return o;
}
impl.MediaStreamTrack = {
    get_kind: function (self, s) { return s.kind; },
    get_id: function (self, s) { return s.id; },
    get_label: function (self, s) { return s.label; },
    get_enabled: function (self, s) { return s.enabled; },
    set_enabled: function (self, v, s) {
        var on = !!v;
        if (on !== s.enabled) { var now = tickNow(); if (s.enabled) s.acc += now - s.since; s.since = now; }
        s.enabled = on;
    },
    get_muted: function (self, s) { return s.muted; },
    get_readyState: function (self, s) { return s.readyState; },
    get_contentHint: function (self, s) { return s.contentHint; },
    set_contentHint: function (self, v, s) {
        var h = String(v), ok = s.kind === 'audio' ? ['', 'speech', 'speech-recognition', 'music'] : ['', 'motion', 'detail', 'text'];
        if (ok.indexOf(h) >= 0) s.contentHint = h;
    },
    stop: function (self, a, s) { s.readyState = 'ended'; if (s.onstop) s.onstop(); },
    clone: function (self, a, s) {
        var c = newTrack(s.kind, { label: s.label, remote: s.remote, muted: s.muted, constraints: s.constraints });
        var cs = slots(c);
        cs.enabled = s.enabled; cs.readyState = s.readyState; cs.contentHint = s.contentHint;
        cs.settings = JSON.parse(JSON.stringify(s.settings));
        cs.captureFps = s.captureFps; cs.acc = 0; cs.since = tickNow();
        if (s.feed) cs.feed = s.feed;
        return c;
    },
    getCapabilities: function (self, a, s) {
        if (s.remote) return {};
        var c = JSON.parse(JSON.stringify(s.kind === 'video' ? VIDEO_CAPS : AUDIO_CAPS));
        c.deviceId = s.settings.deviceId; c.groupId = s.settings.groupId;
        return c;
    },
    getConstraints: function (self, a, s) { return JSON.parse(JSON.stringify(s.constraints)); },
    getSettings: function (self, a, s) { return JSON.parse(JSON.stringify(s.settings)); },
    applyConstraints: function (self, a, s) {
        var c = a[0] === undefined ? {} : a[0];
        if (!isObj(c)) return Promise.reject(TE("Failed to execute 'applyConstraints': The constraints are not an object."));
        var bad = overconstrained(s.kind, c);
        if (bad) return Promise.reject(new global.OverconstrainedError(bad, 'Cannot satisfy constraints'));
        s.constraints = JSON.parse(JSON.stringify(c));
        if (s.display) displayScale(s, c); else applySettings(s, c);
        return Promise.resolve(undefined);
    }
};
function constraintValue(v) {
    if (isObj(v) && !Array.isArray(v)) return v.exact !== undefined ? v.exact : v.ideal !== undefined ? v.ideal : v.max !== undefined ? v.max : v.min;
    return v;
}
function applySettings(s, c) {
    Object.keys(c).forEach(function (k) {
        if (k === 'advanced') return;
        var v = constraintValue(c[k]);
        if (v === undefined || isObj(v)) return;
        if (k === 'width' || k === 'height' || k === 'frameRate' || k === 'sampleRate' || k === 'channelCount') {
            var caps = (s.kind === 'video' ? VIDEO_CAPS : AUDIO_CAPS)[k];
            if (caps) v = Math.max(caps.min, Math.min(caps.max, Number(v)));
            s.settings[k] = Number(v);
            if (s.kind === 'video') s.settings.aspectRatio = s.settings.width / s.settings.height;
        } else if (k in s.settings) s.settings[k] = v;
    });
}
/* (an exact or a min/max constraint the fake device can't meet: its name) */
function overconstrained(kind, c) {
    var caps = kind === 'video' ? VIDEO_CAPS : AUDIO_CAPS;
    var names = Object.keys(c).filter(function (k) { return k !== 'advanced'; });
    for (var i = 0; i < names.length; i++) {
        var k = names[i], v = c[k];
        if (!isObj(v) || Array.isArray(v)) continue;
        var cap = caps[k];
        if (k === 'deviceId' && v.exact !== undefined) {
            var ids = [].concat(v.exact).map(String);
            if (ids.indexOf(DEVICES[kind].id) < 0) return k;
            continue;
        }
        if (!cap) { if (v.exact !== undefined && k !== 'groupId') return k; continue; }
        if (cap.min !== undefined) {
            if (v.exact !== undefined && (Number(v.exact) < cap.min || Number(v.exact) > cap.max)) return k;
            if (v.min !== undefined && Number(v.min) > cap.max) return k;
            if (v.max !== undefined && Number(v.max) < cap.min) return k;
        } else if (v.exact !== undefined && cap.length && cap.indexOf(v.exact) < 0) return k;
    }
    return null;
}

impl.MediaStream = {
    construct: function (self, a, s) {
        s.id = uuid(); s.tracks = [];
        var src = a[0];
        if (src !== undefined) {
            var ss = slots(src);
            if (ss && ss.tracks) s.tracks = ss.tracks.slice();
            else if (isObj(src) && typeof src[Symbol.iterator] === 'function') {
                Array.from(src).forEach(function (t) {
                    if (!slots(t) || slots(t).kind === undefined) throw TE("Failed to construct 'MediaStream': A member is not a MediaStreamTrack.");
                    if (s.tracks.indexOf(t) < 0) s.tracks.push(t);
                });
            } else throw TE("Failed to construct 'MediaStream': The argument is not a MediaStream or a sequence of tracks.");
        }
    },
    get_id: function (self, s) { return s.id; },
    get_active: function (self, s) { return s.tracks.some(function (t) { return slots(t).readyState === 'live'; }); },
    getAudioTracks: function (self, a, s) { return s.tracks.filter(function (t) { return slots(t).kind === 'audio'; }); },
    getVideoTracks: function (self, a, s) { return s.tracks.filter(function (t) { return slots(t).kind === 'video'; }); },
    getTracks: function (self, a, s) { return s.tracks.slice(); },
    getTrackById: function (self, a, s) { var id = String(a[0]); for (var i = 0; i < s.tracks.length; i++) if (slots(s.tracks[i]).id === id) return s.tracks[i]; return null; },
    addTrack: function (self, a, s) {
        if (!slots(a[0]) || slots(a[0]).kind === undefined) throw TE("Failed to execute 'addTrack' on 'MediaStream': parameter 1 is not of type 'MediaStreamTrack'.");
        if (s.tracks.indexOf(a[0]) < 0) s.tracks.push(a[0]);
    },
    removeTrack: function (self, a, s) {
        if (!slots(a[0]) || slots(a[0]).kind === undefined) throw TE("Failed to execute 'removeTrack' on 'MediaStream': parameter 1 is not of type 'MediaStreamTrack'.");
        var i = s.tracks.indexOf(a[0]);
        if (i >= 0) s.tracks.splice(i, 1);
    },
    clone: function (self, a, s) {
        var c = new global.MediaStream();
        slots(c).tracks = s.tracks.map(function (t) { return t.clone(); });
        return c;
    }
};
function makeStream(tracks, id) {
    var m = new global.MediaStream();
    var ms = slots(m);
    ms.tracks = tracks.slice();
    if (id) ms.id = id;
    return m;
}
impl.MediaDevices = {
    enumerateDevices: function (self, a, s) {
        var list = [];
        var info = function (kind, d, input) {
            var o = R.create(input ? 'InputDeviceInfo' : 'MediaDeviceInfo', { deviceId: s.granted ? d.id : '', kind: kind, label: s.granted ? d.label : '', groupId: s.granted ? d.group : '' });
            return o;
        };
        list.push(info('audioinput', DEVICES.audio, true));
        list.push(info('videoinput', DEVICES.video, true));
        list.push(info('audiooutput', { id: 'default', group: DEVICES.audio.group, label: 'Fake Speaker' }, false));
        return Promise.resolve(list);
    },
    getSupportedConstraints: function () {
        var o = {};
        ['width', 'height', 'aspectRatio', 'frameRate', 'facingMode', 'resizeMode', 'sampleRate', 'sampleSize', 'echoCancellation', 'autoGainControl',
         'noiseSuppression', 'latency', 'channelCount', 'deviceId', 'groupId', 'backgroundBlur',
         /* (Image Capture's, webrtc_impl5.js) */
         'whiteBalanceMode', 'exposureMode', 'focusMode', 'pointsOfInterest', 'exposureCompensation', 'exposureTime', 'colorTemperature', 'iso',
         'brightness', 'contrast', 'saturation', 'sharpness', 'focusDistance', 'pan', 'tilt', 'zoom', 'torch'].forEach(function (k) { o[k] = true; });
        return o;
    },
    getUserMedia: function (self, a, s) {
        var c = a[0] === undefined ? {} : a[0];
        if (!isObj(c)) return Promise.reject(TE("Failed to execute 'getUserMedia': The constraints are not an object."));
        var want = function (v) { return v !== undefined && v !== false; };
        if (!want(c.audio) && !want(c.video)) return Promise.reject(TE("Failed to execute 'getUserMedia' on 'MediaDevices': At least one of audio and video must be requested"));
        if (global.isSecureContext === false) return Promise.reject(DE('NotAllowedError', 'getUserMedia needs a secure context.'));
        /* (the camera and microphone permissions policy features: a document they are disabled in is refused) */
        var ppa = global.__cyberPermissionsPolicyAllows;
        if (typeof ppa === 'function' && ((want(c.video) && !ppa('camera')) || (want(c.audio) && !ppa('microphone'))))
            return Promise.reject(DE('NotAllowedError', 'Permission denied by permissions policy.'));
        var tracks = [];
        try {
            ['audio', 'video'].forEach(function (k) {
                if (!want(c[k])) return;
                var cc = isObj(c[k]) ? c[k] : {};
                /* (pan, tilt and zoom asked of getUserMedia: true or a value, never a range or an exact one, Image Capture 6.2) */
                if (k === 'video') ['pan', 'tilt', 'zoom'].forEach(function (p) {
                    var pv = cc[p];
                    if (isObj(pv) && (pv.min !== undefined || pv.max !== undefined || pv.exact !== undefined)) throw TE("Failed to execute 'getUserMedia' on 'MediaDevices': '" + p + "' may not be a range or an exact value.");
                });
                var bad = overconstrained(k, cc);
                if (bad) throw new global.OverconstrainedError(bad, 'Cannot satisfy constraints');
                var t = newTrack(k, { constraints: JSON.parse(JSON.stringify(cc)) });
                applySettings(slots(t), cc);
                tracks.push(t);
            });
        } catch (e) { return Promise.reject(e); }
        s.granted = true;
        return new Promise(function (resolve) { task(function () { resolve(makeStream(tracks)); }); });
    },
    /* (Screen Capture 5.1: with transient activation, a monitor-sized fake surface; max constraints scale it down, exact
     * sizes too, keeping its shape; min, exact and advanced are TypeErrors) */
    getDisplayMedia: function (self, a, s) {
        var o = a[0] === undefined || a[0] === null ? {} : a[0];
        if (!isObj(o)) return Promise.reject(TE("Failed to execute 'getDisplayMedia': The provided value is not of type 'DisplayMediaStreamOptions'."));
        var v = o.video === undefined ? true : o.video, au = o.audio === undefined ? false : o.audio, ctl = o.controller;
        if (ctl !== undefined && !(R.has(ctl) && global.CaptureController && ctl instanceof global.CaptureController))
            return Promise.reject(TE("Failed to execute 'getDisplayMedia': Failed to read the 'controller' property: The provided value is not of type 'CaptureController'."));
        if (!(typeof global.__cyberTransientActivation === 'function' ? global.__cyberTransientActivation() : false))
            return Promise.reject(DE('InvalidStateError', 'getDisplayMedia requires transient activation.'));
        if (typeof global.__cyberConsumeActivation === 'function') global.__cyberConsumeActivation();
        if (v === false) return Promise.reject(TE("Failed to execute 'getDisplayMedia': video must be requested."));
        var vc = isObj(v) ? v : {};
        var bad = function (c) {
            if (!isObj(c)) return null;
            if (c.advanced !== undefined) return TE("Failed to execute 'getDisplayMedia': advanced constraints are not allowed.");
            var ks = Object.keys(c);
            for (var i = 0; i < ks.length; i++) {
                var x = c[ks[i]];
                if (isObj(x) && !Array.isArray(x) && (x.min !== undefined || x.exact !== undefined)) return TE("Failed to execute 'getDisplayMedia': min and exact constraints are not allowed.");
            }
            return null;
        };
        var e = bad(vc) || bad(au);
        if (e) return Promise.reject(e);
        if (ctl !== undefined) {
            var cs = slots(ctl);
            if (cs.bound) return Promise.reject(DE('InvalidStateError', 'The CaptureController is already bound to a capture.'));
            cs.bound = true;
        }
        var over = null;
        ['width', 'height', 'frameRate'].forEach(function (k) { var x = vc[k]; if (isObj(x) && x.max !== undefined && !(Number(x.max) > 0)) over = k; });
        if (over) return Promise.reject(new global.OverconstrainedError(over, 'Cannot satisfy constraints'));
        var t = newTrack('video', { label: 'screen:0', constraints: JSON.parse(JSON.stringify(vc)) });
        var ts = slots(t);
        ts.display = true;
        ts.settings = { width: 1920, height: 1080, aspectRatio: 1920 / 1080, frameRate: 30, resizeMode: 'crop-and-scale', deviceId: 'screen:0', groupId: '',
                        displaySurface: vc.displaySurface !== undefined && typeof vc.displaySurface === 'string' ? String(vc.displaySurface) : 'monitor',
                        logicalSurface: true, cursor: 'always' };
        displayScale(ts, vc);
        if (ctl !== undefined) { slots(ctl).track = t; slots(ctl).started = true; }
        var tracks = [t];
        if (au !== false) tracks.push(newTrack('audio', { label: 'System Audio' }));
        return new Promise(function (resolve) { task(function () { resolve(makeStream(tracks)); }); });
    }
};
/* (a display track's size: the surface scaled down to fit max width/height, or to an exact width or height, its shape kept) */
function displayScale(ts, c) {
    var W = 1920, H = 1080, w = W, h = H;
    var num = function (x) { if (x === undefined) return undefined; if (isObj(x)) return x.max !== undefined ? Number(x.max) : x.ideal !== undefined ? Number(x.ideal) : undefined; return Number(x); };
    var mw = c.width, mh = c.height;
    var exactW = mw !== undefined && !isObj(mw), exactH = mh !== undefined && !isObj(mh);
    if (exactW) { w = Math.max(1, Math.round(num(mw))); h = Math.max(1, Math.round(w * H / W)); }
    else if (exactH) { h = Math.max(1, Math.round(num(mh))); w = Math.max(1, Math.round(h * W / H)); }
    else {
        var s = 1, xw = num(mw), xh = num(mh);
        if (xw !== undefined && xw < W) s = Math.min(s, xw / W);
        if (xh !== undefined && xh < H) s = Math.min(s, xh / H);
        w = Math.max(1, Math.floor(W * s)); h = Math.max(1, Math.floor(H * s));
    }
    ts.settings.width = w; ts.settings.height = h; ts.settings.aspectRatio = w / h;
    var fr = num(c.frameRate);
    ts.settings.frameRate = fr !== undefined ? Math.max(1, Math.min(30, fr)) : 30;
}
impl.CaptureController = {
    construct: function (self, a, s) { s.bound = false; s.started = false; s.track = null; },
    setFocusBehavior: function (self, a, s) {
        var b = a[0];
        if (['focus-capturing-application', 'focus-captured-surface', 'no-focus-change'].indexOf(b) < 0)
            throw TE("Failed to execute 'setFocusBehavior' on 'CaptureController': The provided value is not a valid enum value of type CaptureStartFocusBehavior.");
        if (s.track && slots(s.track).readyState === 'ended') throw DE('InvalidStateError', 'The capture has ended.');
        if (s.decided) throw DE('InvalidStateError', 'The focus decision was already made.');
        if (s.started) {
            var ds = slots(s.track).settings.displaySurface;
            if (ds === 'monitor') throw DE('InvalidStateError', 'A monitor capture has no focus behavior.');
            s.decided = true;
        }
    }
};
impl.MediaDeviceInfo = { toJSON: function (self, a, s) { return { deviceId: s.deviceId, kind: s.kind, label: s.label, groupId: s.groupId }; } };
impl.InputDeviceInfo = {
    toJSON: impl.MediaDeviceInfo.toJSON,
    getCapabilities: function (self, a, s) { if (!s.deviceId) return {}; var c = JSON.parse(JSON.stringify(s.kind === 'videoinput' ? VIDEO_CAPS : AUDIO_CAPS)); c.deviceId = s.deviceId; c.groupId = s.groupId; return c; }
};
impl.OverconstrainedError = {
    parentArgs: function (a) { return [a.length > 1 ? String(a[1]) : '', 'OverconstrainedError']; },
    construct: function (self, a, s) { s.constraint = String(a[0]); }
};

/* ================================================================ RTC value types */
var SDP_TYPES = ['offer', 'pranswer', 'answer', 'rollback'];
impl.RTCSessionDescription = {
    construct: function (self, a, s) {
        var o = a[0];
        if (!isObj(o)) throw TE("Failed to construct 'RTCSessionDescription': parameter 1 is not an object.");
        if (o.type === undefined) throw TE("Failed to construct 'RTCSessionDescription': required member type is undefined.");
        var t = String(o.type);
        if (SDP_TYPES.indexOf(t) < 0) throw TE("Failed to construct 'RTCSessionDescription': The provided value '" + t + "' is not a valid enum value of type RTCSdpType.");
        s.type = t; s.sdp = o.sdp === undefined || o.sdp === null ? '' : String(o.sdp);
    },
    toJSON: function (self, a, s) { return { type: s.type, sdp: s.sdp }; }
};
/* (RFC 8839's candidate-attribute: every field or none, a field that doesn't parse failing the whole) */
function parseCandidate(c) {
    var none = { foundation: null, component: null, priority: null, address: null, protocol: null, port: null, type: null, tcpType: null,
                 relatedAddress: null, relatedPort: null, usernameFragment: null, relayProtocol: null, url: null };
    var m = /^candidate:(\S+) (\S+) (\S+) (\S+) (\S+) (\S+) typ (\S+)(.*)$/i.exec(c);
    if (!m) return none;
    var digits = function (x) { return /^\d+$/.test(x); };
    if (!digits(m[2]) || !digits(m[4]) || !digits(m[6])) return none;
    /* (RFC 8839 5.1: foundation 1*32 ice-char, priority 1*10 DIGIT in 1..2^31-1) */
    if (!/^[A-Za-z0-9+\/]{1,32}$/.test(m[1]) || m[4].length > 10) return none;
    var comp = Number(m[2]), port = Number(m[6]), proto = m[3].toLowerCase(), type = m[7].toLowerCase();
    if (comp < 1 || comp > 256 || port > 65535 || Number(m[4]) < 1 || Number(m[4]) > 2147483647) return none;
    if (proto !== 'udp' && proto !== 'tcp') return none;
    if (['host', 'srflx', 'prflx', 'relay'].indexOf(type) < 0) return none;
    var out = Object.assign({}, none);
    out.foundation = m[1]; out.component = comp === 1 ? 'rtp' : comp === 2 ? 'rtcp' : null;
    out.protocol = proto; out.priority = Number(m[4]); out.address = m[5]; out.port = port; out.type = type;
    var rest = m[8].trim() ? m[8].trim().split(/\s+/) : [];
    var i = 0;
    /* (raddr and rport first, then a TCP candidate's tcptype, then extensions) */
    if (rest[i] && rest[i].toLowerCase() === 'raddr') { if (i + 1 >= rest.length) return none; out.relatedAddress = rest[i + 1]; i += 2; }
    if (rest[i] && rest[i].toLowerCase() === 'rport') { var rv = rest[i + 1]; if (rv === undefined || !digits(rv) || Number(rv) > 65535) return none; out.relatedPort = Number(rv); i += 2; }
    if (proto === 'tcp') {
        if (rest[i] && rest[i].toLowerCase() === 'tcptype') {
            var tv = rest[i + 1];
            if (tv === undefined || ['active', 'passive', 'so'].indexOf(tv.toLowerCase()) < 0) return none;
            out.tcpType = tv.toLowerCase();
            i += 2;
        } else if (type !== 'relay') return none;
    }
    for (; i + 1 < rest.length; i += 2) {
        var k = rest[i].toLowerCase(), v = rest[i + 1];
        if (k === 'raddr' || k === 'rport') return none;
        if (k === 'tcptype') return none;
    }
    if ((out.relatedAddress === null) !== (out.relatedPort === null)) return none;
    if (type !== 'host' && out.relatedAddress === null) return none;
    return out;
}
impl.RTCIceCandidate = {
    construct: function (self, a, s) {
        var o = a[0] === undefined || a[0] === null ? {} : a[0];
        if (!isObj(o)) throw TE("Failed to construct 'RTCIceCandidate': The provided value is not of type 'RTCIceCandidateInit'.");
        var cand = o.candidate === undefined ? '' : String(o.candidate);
        var mid = o.sdpMid === undefined || o.sdpMid === null ? null : String(o.sdpMid);
        var idx = o.sdpMLineIndex === undefined || o.sdpMLineIndex === null ? null : Number(o.sdpMLineIndex) & 0xffff;
        if (mid === null && idx === null) throw TE("Failed to construct 'RTCIceCandidate': sdpMid and sdpMLineIndex are both null.");
        s.candidate = cand; s.sdpMid = mid; s.sdpMLineIndex = idx;
        var p = parseCandidate(cand);
        Object.keys(p).forEach(function (k) { s[k] = p[k]; });
        s.usernameFragment = o.usernameFragment === undefined || o.usernameFragment === null ? null : String(o.usernameFragment);
        if (o.relayProtocol !== undefined) s.relayProtocol = o.relayProtocol;
        if (o.url !== undefined) s.url = o.url;
    },
    toJSON: function (self, a, s) { return { candidate: s.candidate, sdpMid: s.sdpMid, sdpMLineIndex: s.sdpMLineIndex, usernameFragment: s.usernameFragment }; }
};
impl.RTCError = {
    parentArgs: function (a) { return [a.length > 1 ? String(a[1]) : '', 'OperationError']; },
    construct: function (self, a, s) {
        var o = a[0];
        if (!isObj(o)) throw TE("Failed to construct 'RTCError': parameter 1 is not an object.");
        if (o.errorDetail === undefined) throw TE("Failed to construct 'RTCError': required member errorDetail is undefined.");
        var d = String(o.errorDetail);
        if (['data-channel-failure', 'dtls-failure', 'fingerprint-failure', 'sctp-failure', 'sdp-syntax-error', 'hardware-encoder-not-available', 'hardware-encoder-error'].indexOf(d) < 0)
            throw TE("Failed to construct 'RTCError': The provided value '" + d + "' is not a valid enum value of type RTCErrorDetailType.");
        s.errorDetail = d;
        s.sdpLineNumber = o.sdpLineNumber === undefined ? null : Number(o.sdpLineNumber) | 0;
        s.sctpCauseCode = o.sctpCauseCode === undefined ? null : Number(o.sctpCauseCode) | 0;
        s.receivedAlert = o.receivedAlert === undefined ? null : Number(o.receivedAlert) >>> 0;
        s.sentAlert = o.sentAlert === undefined ? null : Number(o.sentAlert) >>> 0;
        s.httpRequestStatusCode = o.httpRequestStatusCode === undefined ? null : Number(o.httpRequestStatusCode) | 0;
    }
};

/* ---- certificates ---- */
impl.RTCCertificate = {
    get_expires: function (self, s) { return s.expires; },
    getFingerprints: function (self, a, s) { return [{ algorithm: 'sha-256', value: s.fingerprint }]; }
};
function newCertificate(expiresMs) {
    var fp = [];
    for (var i = 0; i < 32; i++) fp.push(('0' + Math.floor(Math.random() * 256).toString(16).toUpperCase()).slice(-2));
    var c = R.create('RTCCertificate', { expires: Date.now() + expiresMs, fingerprint: fp.join(':') });
    return c;
}
function generateCertificate(alg) {
    var name = isObj(alg) ? String(alg.name) : String(alg);
    var o = isObj(alg) ? alg : {};
    var ok = false;
    if (/^RSASSA-PKCS1-v1_5$/i.test(name)) {
        var hash = isObj(o.hash) ? String(o.hash.name) : String(o.hash);
        var ml = Number(o.modulusLength), pe = o.publicExponent;
        var e = pe && pe.length ? Array.from(pe).reduce(function (x, b) { return x * 256 + b; }, 0) : 0;
        ok = /^SHA-256$/i.test(hash) && ml >= 1024 && ml <= 4096 && e === 65537;
    } else if (/^ECDSA$/i.test(name)) ok = String(o.namedCurve) === 'P-256';
    if (!ok) return Promise.reject(DE('NotSupportedError', 'The certificate algorithm is not supported.'));
    if (o.expires !== undefined) { var ev = Number(o.expires); if (!isFinite(ev) || ev < 0 || ev > 18446744073709551615 || typeof o.expires === 'object' && o.expires !== null && !isFinite(ev)) return Promise.reject(TE('expires is not a valid unsigned long long.')); }
    var exp = o.expires !== undefined ? Math.min(Math.trunc(Number(o.expires)), 31536000000) : 2592000000;
    return Promise.resolve(newCertificate(exp));
}
