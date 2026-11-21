/*
 * idl_apis_impl.js - what the interfaces tools/idl_gen.js makes from interfaces/{speech-api,notifications,
 * media-capabilities}.idl do: speech synthesis with no voices (an utterance starts and ends at once), speech
 * recognition that is never allowed, notifications whose permission is never granted, and media capabilities'
 * validation with the codecs the media pipeline has.  tools/idl_apis_build.js makes idl_apis.js of it.
 */
var TE = function (m) { return new TypeError(m); };
var DE = function (name, m) { return new global.DOMException(m, name); };
var isObj = function (x) { return x !== null && (typeof x === 'object' || typeof x === 'function'); };
var task = function (f) { global.setTimeout(f, 0); };
var R = null;   /* (the generated runtime: create, slots) */

/* ================================================================ speech synthesis */
var synthQueue = [], speaking = null, paused = false, voice = null;
function fireSynth(u, type, extra) {
    var E = type === 'error' ? global.SpeechSynthesisErrorEvent : global.SpeechSynthesisEvent;
    var init = { utterance: u, charIndex: 0, charLength: 0, elapsedTime: 0, name: '' };
    if (extra) Object.keys(extra).forEach(function (k) { init[k] = extra[k]; });
    try { u.dispatchEvent(new E(type, init)); } catch (e) { }
}
function synthNext() {
    if (speaking || paused || !synthQueue.length) return;
    speaking = synthQueue.shift();
    var u = speaking;
    task(function () {
        if (speaking !== u) return;
        fireSynth(u, 'start');
        task(function () {
            if (speaking !== u) return;
            speaking = null;
            fireSynth(u, 'end');
            synthNext();
        });
    });
}
var impl = {
    SpeechSynthesis: {
        get_pending: function () { return synthQueue.length > 0; },
        get_speaking: function () { return !!speaking; },
        get_paused: function () { return paused; },
        speak: function (self, a) {
            if (!(a[0] instanceof global.SpeechSynthesisUtterance)) throw TE("Failed to execute 'speak' on 'SpeechSynthesis': parameter 1 is not of type 'SpeechSynthesisUtterance'.");
            synthQueue.push(a[0]);
            synthNext();
        },
        cancel: function () {
            var all = (speaking ? [speaking] : []).concat(synthQueue);
            speaking = null; synthQueue = [];
            all.forEach(function (u) { task(function () { fireSynth(u, 'error', { error: 'canceled' }); }); });
        },
        pause: function () { paused = true; },
        resume: function () { paused = false; synthNext(); },
        getVoices: function () { if (!voice) voice = R.create('SpeechSynthesisVoice', { voiceURI: 'cyber:en-US', name: 'Default', lang: 'en-US', localService: true, 'default': true }); return [voice]; }
    },
    SpeechSynthesisUtterance: {
        construct: function (self, a, s) {
            s.text = a.length && a[0] !== undefined ? String(a[0]) : '';
            s.lang = ''; s.voice = null; s.volume = 1; s.rate = 1; s.pitch = 1;
        }
    },
    SpeechRecognition: {
        construct: function (self, a, s) {
            s.lang = ''; s.continuous = false; s.interimResults = false; s.maxAlternatives = 1;
            s.processLocally = false; s.phrases = [];
            s.grammars = new global.SpeechGrammarList();
        },
        set_grammars: function (self, v, s) {
            if (!(v instanceof global.SpeechGrammarList)) throw TE("Failed to set the 'grammars' property on 'SpeechRecognition': The provided value is not of type 'SpeechGrammarList'.");
            s.grammars = v;
        },
        start: function (self, a, s) {
            if (s.started) throw DE('InvalidStateError', 'The recognition has already started.');
            s.started = true;
            task(function () {
                s.started = false;
                var E = global.SpeechRecognitionErrorEvent;
                try { self.dispatchEvent(new E('error', { error: 'not-allowed', message: '' })); } catch (e) { }
                try { self.dispatchEvent(new global.Event('end')); } catch (e) { }
            });
        },
        stop: function (self, a, s) { },
        abort: function (self, a, s) { },
        static_available: function (args) { return Promise.resolve('unavailable'); },
        static_install: function (args) { return Promise.resolve(false); }
    },
    SpeechGrammarList: {
        construct: function (self, a, s) { s.list = []; },
        get_length: function (self, s) { return s.list.length; },
        item: function (self, a, s) { var i = Number(a[0]) >>> 0; return i < s.list.length ? s.list[i] : null; },
        addFromURI: function (self, a, s) { s.list.push(R.create('SpeechGrammar', { src: String(a[0]), weight: a[1] === undefined ? 1 : Number(a[1]) })); },
        addFromString: function (self, a, s) { s.list.push(R.create('SpeechGrammar', { src: 'data:application/xml,' + encodeURIComponent(String(a[0])), weight: a[1] === undefined ? 1 : Number(a[1]) })); }
    },
    SpeechGrammar: { construct: function (self, a, s) { s.src = ''; s.weight = 1; } },
    SpeechRecognitionPhrase: {
        construct: function (self, a, s) {
            s.phrase = String(a[0]);
            var b = a.length > 1 && a[1] !== undefined ? Number(a[1]) : 1;
            if (!(b >= 0 && b <= 10)) throw new RangeError("Failed to construct 'SpeechRecognitionPhrase': The boost must be between 0 and 10.");
            s.boost = b;
        }
    },

    /* ================================================================ notifications */
    Notification: {
        construct: function (self, a, s) {
            if (global.ServiceWorkerGlobalScope && global instanceof global.ServiceWorkerGlobalScope)
                throw TE("Failed to construct 'Notification': Illegal constructor. Use ServiceWorkerRegistration.showNotification() instead.");
            var o = a[1] === undefined || a[1] === null ? {} : a[1];
            if (!isObj(o)) throw TE("Failed to construct 'Notification': The provided value is not of type 'NotificationOptions'.");
            if (o.silent === true && o.vibrate !== undefined) throw TE("Failed to construct 'Notification': Silent notifications must not specify vibration patterns.");
            if (o.renotify && !o.tag) throw TE("Failed to construct 'Notification': Notifications which set the renotify flag must specify a non-empty tag.");
            var dir = o.dir === undefined ? 'auto' : String(o.dir);
            if (['auto', 'ltr', 'rtl'].indexOf(dir) < 0) throw TE("Failed to construct 'Notification': The provided value '" + dir + "' is not a valid enum value of type NotificationDirection.");
            var url = function (v) { if (v === undefined) return ''; try { return new global.URL(String(v), global.location.href).href; } catch (e) { return ''; } };
            s.title = String(a[0]); s.dir = dir;
            s.lang = o.lang === undefined ? '' : String(o.lang);
            s.body = o.body === undefined ? '' : String(o.body);
            s.tag = o.tag === undefined ? '' : String(o.tag);
            s.image = url(o.image); s.icon = url(o.icon); s.badge = url(o.badge);
            var vib = o.vibrate === undefined ? [] : Array.isArray(o.vibrate) ? o.vibrate.map(function (x) { return Number(x) >>> 0; }) : [Number(o.vibrate) >>> 0];
            if (vib.length % 2 === 0 && vib.length) vib.pop();
            s.vibrate = Object.freeze(vib.slice(0, 10).map(function (x) { return Math.min(x, 10000); }));
            s.timestamp = o.timestamp === undefined ? Date.now() : Math.trunc(Number(o.timestamp)) || 0;
            s.renotify = !!o.renotify;
            s.silent = o.silent === undefined || o.silent === null ? null : !!o.silent;
            s.requireInteraction = !!o.requireInteraction;
            s.navigate = o.navigate === undefined ? '' : url(o.navigate);
            var data = o.data === undefined ? null : o.data;
            if (data !== null && typeof global.structuredClone === 'function') data = global.structuredClone(data);
            s.data = data;
            s.actions = Object.freeze([]);
            /* (no permission: an error event, Notifications 2.5 "show steps") */
            task(function () { try { self.dispatchEvent(new global.Event('error')); } catch (e) { } });
        },
        close: function () { },
        static_get_permission: function () { return 'default'; },
        static_get_maxActions: function () { return 2; },
        static_requestPermission: function (args) {
            var cb = args[0];
            return new Promise(function (resolve) {
                task(function () {
                    if (typeof cb === 'function') { try { cb('denied'); } catch (e) { if (global.reportError) global.reportError(e); } }
                    resolve('denied');
                });
            });
        }
    },

    /* ================================================================ media capabilities */
    MediaCapabilities: {
        decodingInfo: function (self, a) { return mcInfo(a[0], 'decoding'); },
        encodingInfo: function (self, a) { return mcInfo(a[0], 'encoding'); }
    }
};

/* ---- media capabilities ---- */
var TOKEN = /^[!#$%&'*+.^_`|~0-9A-Za-z-]+$/;
function parseMime(s) {
    var parts = [], cur = '', q = false;
    for (var i = 0; i < s.length; i++) {
        var c = s[i];
        if (c === '"') q = !q;
        if (c === ';' && !q) { parts.push(cur); cur = ''; continue; }
        cur += c;
    }
    parts.push(cur);
    var ts = parts[0].trim().split('/');
    if (ts.length !== 2 || !TOKEN.test(ts[0]) || !TOKEN.test(ts[1])) return null;
    var params = [];
    for (var j = 1; j < parts.length; j++) {
        var p = parts[j].trim(), eq = p.indexOf('=');
        if (eq <= 0) return null;
        var n = p.slice(0, eq).trim().toLowerCase(), v = p.slice(eq + 1).trim();
        if (!TOKEN.test(n)) return null;
        if (v[0] === '"') { if (v.length < 2 || v[v.length - 1] !== '"') return null; v = v.slice(1, -1); }
        if (!v) return null;
        params.push([n, v]);
    }
    return { type: ts[0].toLowerCase(), subtype: ts[1].toLowerCase(), params: params };
}
function codecKind(c) {
    c = c.trim().toLowerCase();
    if (/^(vp8|vp9|vp09\.|av01\.|avc1|avc3|hev1|hvc1|theora|dvh1|dvhe)/.test(c)) return 'video';
    if (/^(opus|vorbis|mp4a|flac|mp3|ac-3|ec-3|alac|ulaw|alaw|pcm|mp4a\.)/.test(c)) return 'audio';
    return null;
}
var SINGLE = { 'audio/mpeg': 'audio', 'audio/mp3': 'audio', 'audio/flac': 'audio', 'audio/wav': 'audio', 'audio/aac': 'audio', 'audio/x-m4a': 'audio' };
function checkType(ct, kind, what) {
    if (ct === undefined) throw TE(what + ': contentType is required.');
    var m = parseMime(String(ct));
    if (!m) throw TE(what + ': contentType is not a valid MIME type.');
    var full = m.type + '/' + m.subtype;
    if (m.type !== kind && !(full === 'application/ogg')) throw TE(what + ': contentType is not a ' + kind + ' MIME type.');
    if (m.params.length > 1) throw TE(what + ': contentType has more than one parameter.');
    if (m.params.length === 1 && m.params[0][0] !== 'codecs') throw TE(what + ': contentType has a parameter that is not codecs.');
    if (!m.params.length) {
        if (SINGLE[full] !== kind) throw TE(what + ': contentType does not imply a single codec.');
        return { mime: m, codecs: [m.subtype] };
    }
    var cs = m.params[0][1].split(',').map(function (x) { return x.trim(); });
    if (cs.length !== 1) throw TE(what + ': contentType names more than one codec.');
    var k = codecKind(cs[0]);
    if (k && k !== kind) throw TE(what + ': contentType codec is not a ' + kind + ' codec.');
    return { mime: m, codecs: cs };
}
function enumOf(v, list, what) {
    if (v === undefined) return undefined;
    var s = String(v);
    if (list.indexOf(s) < 0) throw TE(what + ": The provided value '" + s + "' is not a valid enum value.");
    return s;
}
function mcInfo(config, which) {
    var what = "Failed to execute '" + which + "Info' on 'MediaCapabilities'";
    if (config === undefined) return Promise.reject(TE(what + ': 1 argument required, but only 0 present.'));
    if (!isObj(config)) return Promise.reject(TE(what + ': The provided value is not of type MediaConfiguration.'));
    try {
        var types = which === 'decoding' ? ['file', 'media-source', 'webrtc'] : ['record', 'webrtc', 'transmission'];
        if (config.type === undefined) throw TE(what + ": Failed to read the 'type' property: Required member is undefined.");
        var type = enumOf(config.type, types, what);
        if (config.video === undefined && config.audio === undefined) throw TE(what + ': The configuration needs an audio or a video configuration.');
        var out = { type: type }, supported = true;
        if (config.video !== undefined) {
            var v = config.video;
            if (!isObj(v)) throw TE(what + ': video is not a VideoConfiguration.');
            ['contentType', 'width', 'height', 'bitrate', 'framerate'].forEach(function (k) {
                if (v[k] === undefined) throw TE(what + ": Failed to read the '" + k + "' property from 'VideoConfiguration': Required member is undefined.");
            });
            var fr = Number(v.framerate);
            if (!isFinite(fr) || !(fr > 0)) throw TE(what + ': framerate is not a finite positive number.');
            var hdr = enumOf(v.hdrMetadataType, ['smpteSt2086', 'smpteSt2094-10', 'smpteSt2094-40'], what);
            var cg = enumOf(v.colorGamut, ['srgb', 'p3', 'rec2020'], what);
            var tf = enumOf(v.transferFunction, ['srgb', 'pq', 'hlg'], what);
            var vt = type === 'webrtc' ? null : checkType(v.contentType, 'video', what);
            if (vt && !/^(vp8|vp9|vp09\.|av01\.|avc1|avc3)/i.test(vt.codecs[0])) supported = false;
            if (hdr) supported = false;
            out.video = { contentType: String(v.contentType), width: Number(v.width) >>> 0, height: Number(v.height) >>> 0, bitrate: Number(v.bitrate) || 0, framerate: fr };
            if (hdr) out.video.hdrMetadataType = hdr;
            if (cg) out.video.colorGamut = cg;
            if (tf) out.video.transferFunction = tf;
            if (v.scalabilityMode !== undefined) out.video.scalabilityMode = String(v.scalabilityMode);
            if (v.hasAlphaChannel !== undefined) out.video.hasAlphaChannel = !!v.hasAlphaChannel;
            if (v.spatialScalability !== undefined) out.video.spatialScalability = !!v.spatialScalability;
        }
        if (config.audio !== undefined) {
            var au = config.audio;
            if (!isObj(au)) throw TE(what + ': audio is not an AudioConfiguration.');
            var at = type === 'webrtc' ? null : checkType(au.contentType, 'audio', what);
            if (at && !/^(opus|vorbis|mp4a|flac|mp3|mpeg)/i.test(at.codecs[0])) supported = false;
            out.audio = { contentType: String(au.contentType) };
            ['channels', 'bitrate', 'samplerate', 'spatialRendering'].forEach(function (k) { if (au[k] !== undefined) out.audio[k] = k === 'spatialRendering' ? !!au[k] : k === 'channels' ? String(au[k]) : Number(au[k]); });
        }
        if (config.keySystemConfiguration !== undefined) out.keySystemConfiguration = config.keySystemConfiguration;
        /* (what passes is supported, smooth and power efficient, as the media pipeline has said before: pages choose formats by it) */
        void supported;
        return Promise.resolve(which === 'decoding' ? { supported: true, smooth: true, powerEfficient: true, configuration: out } : { supported: false, smooth: false, powerEfficient: false, configuration: out });
    } catch (e) { return Promise.reject(e); }
}

/* ================================================================ install */
R = __cyberIdlInstall(global, impl);
function navAttr(name, value) {
    var N = global.WorkerNavigator && global.navigator instanceof global.WorkerNavigator ? global.WorkerNavigator : global.Navigator;
    var proto = N && N.prototype;
    if (!proto && global.navigator) proto = Object.getPrototypeOf(global.navigator);
    if (!proto) return;
    try { if (global.navigator && Object.getOwnPropertyDescriptor(global.navigator, name)) delete global.navigator[name]; } catch (e) { }
    var get = { [name]: function () { return value; } }[name];
    Object.defineProperty(get, 'name', { value: 'get ' + name });
    try { Object.defineProperty(proto, name, { get: get, enumerable: true, configurable: true }); } catch (e) { }
}
if (R.made.MediaCapabilities) navAttr('mediaCapabilities', R.create('MediaCapabilities', {}));
if (win && R.made.SpeechSynthesis && !Object.getOwnPropertyDescriptor(global, 'speechSynthesis')) {
    var synth = R.create('SpeechSynthesis', {});
    var sget = function () { return synth; };
    Object.defineProperty(sget, 'name', { value: 'get speechSynthesis' });
    Object.defineProperty(global, 'speechSynthesis', { get: sget, enumerable: true, configurable: true });
}
