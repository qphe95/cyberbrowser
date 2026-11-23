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
            if (global.ServiceWorkerGlobalScope && global instanceof global.ServiceWorkerGlobalScope && !global.__cyberNotifInternal)
                throw TE("Failed to construct 'Notification': Illegal constructor. Use ServiceWorkerRegistration.showNotification() instead.");
            var o = a[1] === undefined || a[1] === null ? {} : a[1];
            if (!isObj(o)) throw TE("Failed to construct 'Notification': The provided value is not of type 'NotificationOptions'.");
            if (o.silent === true && o.vibrate !== undefined) throw TE("Failed to construct 'Notification': Silent notifications must not specify vibration patterns.");
            if (o.renotify && !o.tag) throw TE("Failed to construct 'Notification': Notifications which set the renotify flag must specify a non-empty tag.");
            var dir = o.dir === undefined ? 'auto' : String(o.dir);
            if (['auto', 'ltr', 'rtl'].indexOf(dir) < 0) throw TE("Failed to construct 'Notification': The provided value '" + dir + "' is not a valid enum value of type NotificationDirection.");
            var url = function (v) { if (v === undefined) return ''; try { return new global.URL(String(v), global.location.href).href; } catch (e) { return ''; } };
            s.title = String(a[0]); s.dir = dir;
            /* (a valid BCP 47 language tag, else '': well formed, and its language subtag a real one, two letters or a
             * known three-letter code) */
            var langOk = function (t) {
                if (t === '') return true;
                var p = t.toLowerCase().split('-'), i = 0;
                if (!/^[a-z]{2,3}$/.test(p[0])) return false;
                if (p[0].length == 3 && ['fil', 'yue', 'haw', 'ast', 'gsw', 'chr', 'ckb', 'kok', 'mai', 'sat', 'fur', 'nds', 'jbo', 'tlh'].indexOf(p[0]) < 0) return false;
                i = 1;
                if (i < p.length && /^[a-z]{4}$/.test(p[i])) i++;
                if (i < p.length && (/^[a-z]{2}$/.test(p[i]) || /^[0-9]{3}$/.test(p[i]))) i++;
                while (i < p.length && (/^[a-z0-9]{5,8}$/.test(p[i]) || /^[0-9][a-z0-9]{3}$/.test(p[i]))) i++;
                while (i < p.length && /^[a-wyz0-9]$/.test(p[i])) { i++; var n0 = i; while (i < p.length && /^[a-z0-9]{2,8}$/.test(p[i])) i++; if (i == n0) return false; }
                if (i < p.length && p[i] === 'x') { i++; var n1 = i; while (i < p.length && /^[a-z0-9]{1,8}$/.test(p[i])) i++; if (i == n1) return false; }
                return i == p.length;
            };
            s.lang = o.lang === undefined ? '' : String(o.lang);
            if (!langOk(s.lang)) s.lang = '';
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
            /* (Notifications 2.5 "show steps": a show event with the permission, else an error event) */
            var granted_ = notifPerm() === 'granted';
            task(function () { try { self.dispatchEvent(new global.Event(granted_ ? 'show' : 'error')); } catch (e) { } });
        },
        close: function () { },
        static_get_permission: function () { return notifPerm(); },
        static_get_maxActions: function () { return 2; },
        static_requestPermission: function (args) {
            var cb = args[0];
            return new Promise(function (resolve) {
                task(function () {
                    var p_ = notifPerm() === 'granted' ? 'granted' : 'denied';
                    if (typeof cb === 'function') { try { cb(p_); } catch (e) { if (global.reportError) global.reportError(e); } }
                    resolve(p_);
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

/* (Notification.permission: the permission store's (testdriver set_permission), "default" for prompt; denied outside a secure context) */
function notifPerm() {
    if (!global.isSecureContext) return 'denied';
    var st = typeof global.__cyberPermissionGet === 'function' ? global.__cyberPermissionGet('notifications') : 'prompt';
    return st === 'granted' || st === 'denied' ? st : 'default';
}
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
/* (a WebRTC configuration's contentType: a valid media codec type (its subtype a codec, the codec's parameters), or a
 * valid media type with just a codecs parameter; the right kind either way; a codec supported: { codec, supported }) */
var MC_TOKEN = /^[!#$%&'*+.^_`|~0-9A-Za-z-]+$/;
function mcWebrtcType(ct, kind, what) {
    var str = String(ct), semi = str.indexOf(';'), head = (semi < 0 ? str : str.slice(0, semi)).trim(), sl = head.indexOf('/');
    if (sl < 0) throw TE(what + ': The contentType is not a valid MIME type.');
    var type = head.slice(0, sl).toLowerCase(), sub = head.slice(sl + 1);
    if (!MC_TOKEN.test(type) || !MC_TOKEN.test(sub)) throw TE(what + ': The contentType is not a valid MIME type.');
    if (type !== kind) throw TE(what + ': The contentType is not a ' + kind + ' type.');
    var params = semi < 0 ? [] : str.slice(semi + 1).split(';').map(function (p) { return p.trim(); }).filter(Boolean).map(function (p) {
        var eq = p.indexOf('=');
        if (eq <= 0) throw TE(what + ': The contentType is not a valid MIME type.');
        return p.slice(0, eq).trim().toLowerCase();
    });
    var codecRe = kind === 'video' ? /^(vp8|vp9|av1|h264|h265|ulpfec|flexfec-03|red|rtx)$/i : /^(opus|pcmu|pcma|g722|isac|ilbc|red|cn|telephone-event)$/i;
    if (codecRe.test(sub)) return { codec: true, supported: kind === 'video' ? /^(vp8|vp9|av1|h264)$/i.test(sub) : /^(opus|pcmu|pcma|g722)$/i.test(sub) };
    if (params.length !== 1 || params[0] !== 'codecs') throw TE(what + ': The contentType must have exactly one parameter, codecs.');
    return { codec: false, supported: false };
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
            /* (WebRTC and recording have no HDR metadata, color gamut nor transfer function; recording no scalability mode) */
            if ((type === 'webrtc' || type === 'record') && (v.hdrMetadataType !== undefined || v.colorGamut !== undefined || v.transferFunction !== undefined))
                throw TE(what + ': hdrMetadataType, colorGamut and transferFunction do not apply to ' + type + '.');
            if (type === 'record' && v.scalabilityMode !== undefined) throw TE(what + ': scalabilityMode does not apply to record.');
            var vt = type === 'webrtc' ? null : checkType(v.contentType, 'video', what);
            if (type === 'webrtc') { var wv = mcWebrtcType(v.contentType, 'video', what); if (!wv.supported) supported = false; }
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
            if (type === 'webrtc') { var wa = mcWebrtcType(au.contentType, 'audio', what); if (!wa.supported) supported = false; }
            if (at && !/^(opus|vorbis|mp4a|flac|mp3|mpeg)/i.test(at.codecs[0])) supported = false;
            out.audio = { contentType: String(au.contentType) };
            ['channels', 'bitrate', 'samplerate', 'spatialRendering'].forEach(function (k) { if (au[k] !== undefined) out.audio[k] = k === 'spatialRendering' ? !!au[k] : k === 'channels' ? String(au[k]) : Number(au[k]); });
        }
        if (config.keySystemConfiguration !== undefined) out.keySystemConfiguration = config.keySystemConfiguration;
        /* (what passes is supported, smooth and power efficient, as the media pipeline has said before: pages choose formats by it) */
        void supported;
        /* (WebRTC: as its codecs are supported, either way) */
        if (type === 'webrtc') return Promise.resolve({ supported: supported, smooth: supported, powerEfficient: supported, configuration: out });
        return Promise.resolve(which === 'decoding' ? { supported: true, smooth: true, powerEfficient: true, configuration: out } : { supported: false, smooth: false, powerEfficient: false, configuration: out });
    } catch (e) { return Promise.reject(e); }
}

/* ================================================================ Encrypted Media Extensions: Clear Key's API (sessions,
 * license requests and keys), no decryption behind it */
var EME_INIT = ['cenc', 'keyids', 'webm'];
function emeBytes(v) {
    if (typeof SharedArrayBuffer !== 'undefined' && (v instanceof SharedArrayBuffer || (ArrayBuffer.isView(v) && v.buffer instanceof SharedArrayBuffer)))
        throw TE('The provided ArrayBufferView value must not be shared.');
    if (v instanceof ArrayBuffer) return new Uint8Array(v.slice(0));
    if (ArrayBuffer.isView(v)) return new Uint8Array(v.buffer.slice(v.byteOffset, v.byteOffset + v.byteLength));
    throw TE('The provided value is not of type BufferSource.');
}
function b64url(u) {
    var s = '';
    for (var i = 0; i < u.length; i++) s += String.fromCharCode(u[i]);
    return global.btoa(s).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
}
function unb64url(t) {
    t = String(t).replace(/-/g, '+').replace(/_/g, '/');
    while (t.length % 4) t += '=';
    var s = global.atob(t), u = new Uint8Array(s.length);
    for (var i = 0; i < s.length; i++) u[i] = s.charCodeAt(i);
    return u;
}
/* (a container's codecs as supported: mp4 for avc1/avc3/vp09/mp4a/opus/flac, webm for vp8/vp9/vp09/vorbis/opus) */
function emeTypeOk(ct, audio) {
    var m = /^\s*(audio|video)\/(mp4|webm)\s*(;\s*codecs\s*=\s*"?([^"]*)"?\s*)?$/i.exec(String(ct));
    if (!m) return false;
    var kind = m[1].toLowerCase(), cont = m[2].toLowerCase(), cs = m[4] !== undefined ? m[4].split(',').map(function (x) { return x.trim(); }) : [];
    if (cs.some(function (x) { return !x; })) return false;
    if ((kind === 'audio') !== audio) return false;
    var V = cont === 'mp4' ? /^(avc1|avc3|vp09)(\.|$)/ : /^(vp8|vp9|vp09)(\.|$)/, A = cont === 'mp4' ? /^(mp4a|opus|flac)(\.|$)/ : /^(vorbis|opus)$/;
    for (var i = 0; i < cs.length; i++) {
        var c = cs[i];
        if (audio ? !A.test(c) : !(V.test(c) && !A.test(c))) return false;
        if (/^mp4a/.test(c) && !/^mp4a\.(40\.(2|5|29)|67|6b|69)$/.test(c)) return false;
        if (/^avc[13]\./.test(c) && !/^avc[13]\.[0-9a-f]{6}$/.test(c)) return false;
    }
    return true;
}
function emeConfig(c) {
    if (c === null || typeof c !== 'object') return null;
    var out = { label: c.label === undefined ? '' : String(c.label) };
    var idt = c.initDataTypes === undefined ? [] : Array.from(c.initDataTypes, String);
    if (idt.length) { out.initDataTypes = idt.filter(function (t) { return EME_INIT.indexOf(t) >= 0; }); if (!out.initDataTypes.length) return null; }
    else out.initDataTypes = [];
    var di = c.distinctiveIdentifier === undefined ? 'optional' : String(c.distinctiveIdentifier);
    if (di === 'required') return null;
    out.distinctiveIdentifier = 'not-allowed';
    var ps = c.persistentState === undefined ? 'optional' : String(c.persistentState);
    var st = c.sessionTypes === undefined ? ['temporary'] : Array.from(c.sessionTypes, String);
    if (st.some(function (t) { return t !== 'temporary'; })) return null;
    if (ps === 'required') return null;
    out.persistentState = 'not-allowed';
    out.sessionTypes = st;
    var caps = function (list, audio) {
        if (list === undefined) return [];
        var arr = Array.from(list), ok = [];
        arr.forEach(function (x) {
            var ct = x && x.contentType !== undefined ? String(x.contentType) : '';
            var rob = x && x.robustness !== undefined ? String(x.robustness) : '';
            var es = x && x.encryptionScheme !== undefined ? x.encryptionScheme : undefined;
            if (!ct || rob || !emeTypeOk(ct, audio)) return;
            if (es !== undefined && es !== null && es !== 'cenc' && es !== 'cbcs' && es !== 'cbcs-1-9') return;
            ok.push({ contentType: ct, encryptionScheme: es === undefined ? null : es, robustness: rob });
        });
        return arr.length && !ok.length ? null : ok;
    };
    var a = caps(c.audioCapabilities, true), v = caps(c.videoCapabilities, false);
    if (a === null || v === null) return null;
    if (!a.length && !v.length) return null;
    out.audioCapabilities = a;
    out.videoCapabilities = v;
    return out;
}
/* (init data's key IDs: keyids JSON, cenc 'pssh' boxes of the common system, webm a key ID; null when malformed) */
function emeKeyIds(type, u) {
    if (type === 'webm') return u.length > 0 && u.length <= 512 ? [u] : null;
    if (type === 'keyids') {
        var j;
        try { j = JSON.parse(new global.TextDecoder().decode(u)); } catch (e) { return null; }
        if (!j || !Array.isArray(j.kids) || !j.kids.length) return null;
        try { return j.kids.map(function (k) { if (typeof k !== 'string') throw 0; var b = unb64url(k); if (!b.length || b.length > 512) throw 0; return b; }); } catch (e) { return null; }
    }
    var ids = [], dv = new DataView(u.buffer, u.byteOffset, u.byteLength), off = 0;
    while (off + 8 <= u.length) {
        var size = dv.getUint32(off), tag = String.fromCharCode(u[off + 4], u[off + 5], u[off + 6], u[off + 7]);
        if (size < 8 || off + size > u.length || tag !== 'pssh') return null;
        var ver = u[off + 8];
        if (ver === 1 && off + 32 <= u.length) {
            var n = dv.getUint32(off + 28);
            for (var i = 0; i < n && off + 32 + 16 * (i + 1) <= u.length; i++) ids.push(u.slice(off + 32 + 16 * i, off + 48 + 16 * i));
        }
        off += size;
    }
    return off === u.length ? ids : null;
}
var EME_SESS = new Set();
impl.MediaKeySystemAccess = {
    getConfiguration: function (self, a, s) { return JSON.parse(JSON.stringify(s.config)); },
    createMediaKeys: function (self, a, s) { if (global.origin === 'null') return Promise.reject(DE('NotAllowedError', 'An opaque origin cannot use encrypted media.')); return Promise.resolve(R.create('MediaKeys', { keySystem: s.keySystem })); }
};
impl.MediaKeys = {
    createSession: function (self, a, s) {
        var t = a[0] === undefined ? 'temporary' : String(a[0]);
        if (['temporary', 'persistent-license'].indexOf(t) < 0) throw TE("Failed to execute 'createSession' on 'MediaKeys': The provided value '" + t + "' is not a valid enum value of type MediaKeySessionType.");
        if (t !== 'temporary') throw DE('NotSupportedError', 'Unsupported session type.');
        var closed = {}, p = new Promise(function (res) { closed.res = res; });
        var map = R.create('MediaKeyStatusMap', { map: [] });
        var o = R.create('MediaKeySession', { sessionId: '', expiration: NaN, closed: p, keyStatuses: map, onkeystatuseschange: null, onmessage: null });
        var st = { type: t, state: 'new', closedRes: closed.res, map: map };
        EME_SESS.add(o);
        Object.defineProperty(o, '__eme', { value: st });
        return o;
    },
    setServerCertificate: function (self, a) {
        if (!a.length) return Promise.reject(TE("Failed to execute 'setServerCertificate' on 'MediaKeys': 1 argument required."));
        var u;
        try { u = emeBytes(a[0]); } catch (e) { return Promise.reject(e); }
        if (!u.length) return Promise.reject(TE("Failed to execute 'setServerCertificate' on 'MediaKeys': The serverCertificate is empty."));
        return Promise.resolve(false);
    },
    getStatusForPolicy: function (self, a) {
        var pol = a[0];
        if (pol !== undefined && (pol === null || typeof pol !== 'object')) return Promise.reject(TE('The provided value is not of type MediaKeysPolicy.'));
        return Promise.resolve('usable');
    }
};
function emeStatusFire(o) {
    task(function () {
        var e = new global.Event('keystatuseschange');
        try { o.dispatchEvent(e); } catch (x) { }
    });
}
impl.MediaKeySession = {
    generateRequest: function (self, a, s) {
        var st = self.__eme;
        if (!st || st.state === 'closed' || st.state === 'closing') return Promise.reject(DE('InvalidStateError', 'The session is already closed.'));
        if (st.state !== 'new') return Promise.reject(DE('InvalidStateError', 'The session is already initialized.'));
        var type = String(a[0]), u;
        if (!type) return Promise.reject(TE("Failed to execute 'generateRequest' on 'MediaKeySession': The initDataType parameter is empty."));
        try { u = emeBytes(a[1]); } catch (e) { return Promise.reject(e); }
        if (!u.length) return Promise.reject(TE("Failed to execute 'generateRequest' on 'MediaKeySession': The initData parameter is empty."));
        if (EME_INIT.indexOf(type) < 0) return Promise.reject(DE('NotSupportedError', 'The initDataType is not supported.'));
        var ids = emeKeyIds(type, u);
        if (!ids) return Promise.reject(TE("Failed to execute 'generateRequest' on 'MediaKeySession': The initData is not valid."));
        st.state = 'pending';
        s.sessionId = String(Math.floor(Math.random() * 1e15));
        var msg = new global.TextEncoder().encode(JSON.stringify({ kids: ids.map(b64url), type: st.type })).buffer;
        task(function () {
            var E = global.MediaKeyMessageEvent;
            try { self.dispatchEvent(new E('message', { messageType: 'license-request', message: msg })); } catch (x) { }
        });
        return Promise.resolve(undefined);
    },
    load: function (self, a, s) {
        var st = self.__eme;
        if (!st || st.state !== 'new') return Promise.reject(DE('InvalidStateError', 'The session is already initialized or closed.'));
        if (!String(a[0])) return Promise.reject(TE("Failed to execute 'load' on 'MediaKeySession': The sessionId parameter is empty."));
        return Promise.reject(TE('A temporary session cannot be loaded.'));
    },
    update: function (self, a, s) {
        var st = self.__eme;
        if (!st || st.state === 'closed' || st.state === 'closing') return Promise.reject(DE('InvalidStateError', 'The session is closed.'));
        if (st.state !== 'pending') return Promise.reject(DE('InvalidStateError', 'The session is not initialized.'));
        var u;
        try { u = emeBytes(a[0]); } catch (e) { return Promise.reject(e); }
        if (!u.length) return Promise.reject(TE("Failed to execute 'update' on 'MediaKeySession': The response parameter is empty."));
        if (u.length > 65536) return Promise.reject(TE("Failed to execute 'update' on 'MediaKeySession': The response is too long."));
        var j;
        try { j = JSON.parse(new global.TextDecoder('utf-8', { fatal: true }).decode(u)); } catch (e) { return Promise.reject(TE("Failed to execute 'update' on 'MediaKeySession': The response is not a valid license.")); }
        if (!j || !Array.isArray(j.keys) || !j.keys.length) return Promise.reject(TE("Failed to execute 'update' on 'MediaKeySession': The response is not a valid license."));
        var keys = [];
        try {
            j.keys.forEach(function (k) {
                if (!k || k.kty !== 'oct' || typeof k.k !== 'string' || typeof k.kid !== 'string') throw 0;
                var kid = unb64url(k.kid), kk = unb64url(k.k);
                if (!kid.length || !kk.length) throw 0;
                keys.push(kid);
            });
        } catch (e) { return Promise.reject(TE("Failed to execute 'update' on 'MediaKeySession': The response is not a valid license.")); }
        var ms = R.slotsOf ? null : null;
        void ms;
        var map = st.map.__emeMap || (Object.defineProperty(st.map, '__emeMap', { value: [] }), st.map.__emeMap);
        keys.forEach(function (kid) {
            var key = b64url(kid);
            if (!map.some(function (e) { return b64url(e[0]) === key; })) map.push([kid, 'usable']);
        });
        map.sort(function (x, y) {
            for (var i = 0; i < x[0].length && i < y[0].length; i++) if (x[0][i] !== y[0][i]) return x[0][i] - y[0][i];
            return x[0].length - y[0].length;
        });
        emeStatusFire(self);
        return Promise.resolve(undefined);
    },
    close: function (self, a, s) {
        var st = self.__eme;
        if (!st || st.state === 'closed') return Promise.resolve(undefined);
        if (st.state === 'new') return Promise.reject(DE('InvalidStateError', 'The session is not initialized.'));
        st.state = 'closed';
        var map = st.map.__emeMap;
        if (map && map.length) { map.length = 0; emeStatusFire(self); }
        st.closedRes('closed-by-application');
        return Promise.resolve(undefined);
    },
    remove: function (self, a, s) {
        var st = self.__eme;
        if (!st || st.state === 'closed' || st.state === 'closing') return Promise.reject(DE('InvalidStateError', 'The session is closed.'));
        if (st.state !== 'pending') return Promise.reject(DE('InvalidStateError', 'The session is not initialized.'));
        return Promise.reject(TE('A temporary session cannot be removed.'));
    }
};
var emeMapOf = function (o) { return (o && o.__emeMap) || []; };
var emeFind = function (o, keyId) { var k = b64url(emeBytes(keyId)); var m = emeMapOf(o); for (var i = 0; i < m.length; i++) if (b64url(m[i][0]) === k) return m[i]; return null; };
impl.MediaKeyStatusMap = {
    get_size: function (self) { return emeMapOf(self).length; },
    has: function (self, a) { return !!emeFind(self, a[0]); },
    get: function (self, a) { var e = emeFind(self, a[0]); return e ? e[1] : undefined; }
};

/* ================================================================ install */
/* ================================================================ Media Session: navigator.mediaSession and MediaMetadata
 * (no platform media controls here: what a page sets kept, checked as the spec has it) */
var MS_ACTIONS = ['play', 'pause', 'seekbackward', 'seekforward', 'previoustrack', 'nexttrack', 'skipad', 'stop', 'seekto', 'togglemicrophone',
    'togglecamera', 'togglescreenshare', 'hangup', 'previousslide', 'nextslide', 'enterpictureinpicture', 'voiceactivity'];
var msTE = function (m) { return new TypeError(m); };
/* (sequence<MediaImage>: each image's src made absolute against the document, a frozen array of frozen objects) */
var msImages = function (v, what) {
    if (v === undefined) return Object.freeze([]);
    if (v === null || typeof v !== 'object' || typeof v[Symbol.iterator] !== 'function') throw msTE(what + ": The provided value cannot be converted to a sequence.");
    var out = [];
    Array.from(v).forEach(function (img) {
        if (img === null || typeof img !== 'object') throw msTE(what + ": The provided value is not of type 'MediaImage'.");
        if (img.src === undefined) throw msTE(what + ": Failed to read the 'src' property from 'MediaImage': Required member is undefined.");
        var src;
        try { src = new global.URL(String(img.src), global.document ? global.document.baseURI : undefined).href; } catch (e) { throw msTE(what + ": '" + String(img.src) + "' can't be resolved to a valid URL."); }
        out.push(Object.freeze({ src: src, sizes: img.sizes === undefined ? '' : String(img.sizes), type: img.type === undefined ? '' : String(img.type) }));
    });
    return Object.freeze(out);
};
var msChapters = function (v, what) {
    if (v === undefined) return Object.freeze([]);
    if (v === null || typeof v !== 'object' || typeof v[Symbol.iterator] !== 'function') throw msTE(what + ": The provided value cannot be converted to a sequence.");
    return Object.freeze(Array.from(v).map(function (c) {
        if (c === null || typeof c !== 'object') throw msTE(what + ": The provided value is not of type 'ChapterInformationInit'.");
        var t = c.startTime === undefined ? 0 : Number(c.startTime);
        if (!isFinite(t)) throw msTE(what + ': The provided double value is non-finite.');
        if (t < 0) throw msTE(what + ': The chapter start time must be non-negative.');
        var ci = { title: c.title === undefined ? '' : String(c.title), startTime: t, artwork: msImages(c.artwork, what) };
        return R && R.create ? R.create('ChapterInformation', ci) : Object.freeze(ci);
    }));
};
impl.ChapterInformation = {
    get_title: function (self, s) { return s.title; },
    get_startTime: function (self, s) { return s.startTime; },
    get_artwork: function (self, s) { return s.artwork; }
};
impl.MediaMetadata = {
    construct: function (self, a, s) {
        var what = "Failed to construct 'MediaMetadata'";
        var init = a[0];
        if (init !== undefined && init !== null && typeof init !== 'object') throw msTE(what + ": The provided value is not of type 'MediaMetadataInit'.");
        init = init || {};
        s.title = init.title === undefined ? '' : String(init.title);
        s.artist = init.artist === undefined ? '' : String(init.artist);
        s.album = init.album === undefined ? '' : String(init.album);
        s.artwork = msImages(init.artwork, what);
        s.chapterInfo = msChapters(init.chapterInfo, what);
    },
    get_title: function (self, s) { return s.title; },
    set_title: function (self, v, s) { s.title = String(v); },
    get_artist: function (self, s) { return s.artist; },
    set_artist: function (self, v, s) { s.artist = String(v); },
    get_album: function (self, s) { return s.album; },
    set_album: function (self, v, s) { s.album = String(v); },
    get_artwork: function (self, s) { return s.artwork; },
    set_artwork: function (self, v, s) { s.artwork = msImages(v, "Failed to set the 'artwork' property on 'MediaMetadata'"); },
    get_chapterInfo: function (self, s) { return s.chapterInfo; }
};
impl.MediaSession = {
    get_metadata: function (self, s) { return s.metadata || null; },
    set_metadata: function (self, v, s) {
        if (v !== null && v !== undefined && !(global.MediaMetadata && v instanceof global.MediaMetadata))
            throw msTE("Failed to set the 'metadata' property on 'MediaSession': The provided value is not of type 'MediaMetadata'.");
        s.metadata = v === undefined ? null : v;
    },
    get_playbackState: function (self, s) { return s.playbackState || 'none'; },
    set_playbackState: function (self, v, s) { v = String(v); if (v === 'none' || v === 'paused' || v === 'playing') s.playbackState = v; },
    setActionHandler: function (self, a, s) {
        var what = "Failed to execute 'setActionHandler' on 'MediaSession'";
        var action = String(a[0]), h = a[1];
        if (MS_ACTIONS.indexOf(action) < 0) throw msTE(what + ": The provided value '" + action + "' is not a valid enum value of type MediaSessionAction.");
        if (h !== null && typeof h !== 'function') throw msTE(what + ": The callback provided as parameter 2 is not a function.");
        s.handlers = s.handlers || {};
        if (h === null) delete s.handlers[action]; else s.handlers[action] = h;
    },
    setPositionState: function (self, a, s) {
        var what = "Failed to execute 'setPositionState' on 'MediaSession'";
        var st = a[0];
        if (st !== undefined && st !== null && typeof st !== 'object') throw msTE(what + ": The provided value is not of type 'MediaPositionState'.");
        st = st || {};
        if (st.duration === undefined && st.position === undefined && st.playbackRate === undefined) { s.position = null; return; }
        if (st.duration === undefined) throw msTE(what + ': The duration must be provided.');
        var d = Number(st.duration), p = st.position === undefined ? 0 : Number(st.position), r = st.playbackRate === undefined ? 1 : Number(st.playbackRate);
        if (isNaN(d) || d < 0) throw msTE(what + ': The provided duration cannot be negative.');
        if (!isFinite(p) || p < 0) throw msTE(what + ': The provided position cannot be negative.');
        if (p > d) throw msTE(what + ': The provided position cannot be greater than the duration.');
        if (!isFinite(r) || r === 0) throw msTE(what + ': The provided playbackRate cannot be equal to 0.');
        s.position = { duration: d, position: p, playbackRate: r };
    },
    setMicrophoneActive: function (self, a, s) { return Promise.resolve(undefined); },
    setCameraActive: function (self, a, s) { return Promise.resolve(undefined); },
    setScreenshareActive: function (self, a, s) { return Promise.resolve(undefined); }
};
R = __cyberIdlInstall(global, impl);
/* (EME's partial interfaces: Navigator.requestMediaKeySystemAccess, HTMLMediaElement's media keys; the status map iterable) */
if (R.made.MediaKeys) (function () {
    var NP = global.Navigator && global.Navigator.prototype;
    /* (EME is OFF: 'encrypted-media' is left out of tools/idl_apis_build.js's idl_apis bundle. YouTube feature-detects EME, never calls it, and loads differently: replay nodes 3231 -> 3228 in most runs, calls 8.2M -> 9.4M. With it in, WPT encrypted-media goes 26 -> 255 of 324. The user's call.) */
    var EME_NAV = true;
    if (EME_NAV && NP && !Object.prototype.hasOwnProperty.call(NP, 'requestMediaKeySystemAccess')) {
        var rmksa = function requestMediaKeySystemAccess(keySystem, supportedConfigurations) {
            try {
                if (arguments.length < 2) throw TE("Failed to execute 'requestMediaKeySystemAccess' on 'Navigator': 2 arguments required, but only " + arguments.length + ' present.');
                var ks = String(keySystem);
                if (!ks) throw TE("Failed to execute 'requestMediaKeySystemAccess' on 'Navigator': The keySystem parameter is empty.");
                if (supportedConfigurations === null || (typeof supportedConfigurations !== 'object' && typeof supportedConfigurations !== 'function') || typeof supportedConfigurations[Symbol.iterator] !== 'function')
                    throw TE("Failed to execute 'requestMediaKeySystemAccess' on 'Navigator': The provided value cannot be converted to a sequence.");
                var cfgs = Array.from(supportedConfigurations);
                if (!cfgs.length) throw TE("Failed to execute 'requestMediaKeySystemAccess' on 'Navigator': The supportedConfigurations parameter is empty.");
                if (typeof global.__cyberPermissionsPolicyAllows === 'function' && !global.__cyberPermissionsPolicyAllows('encrypted-media'))
                    return Promise.reject(DE('SecurityError', 'requestMediaKeySystemAccess is disabled by permissions policy.'));
                /* (the configurations are chosen in parallel, the promise settled from a task) */
                var found = null;
                if (ks === 'org.w3.clearkey')
                    for (var i = 0; i < cfgs.length && !found; i++) found = emeConfig(cfgs[i]);
                return new Promise(function (res, rej) {
                    task(function () {
                        if (found) res(R.create('MediaKeySystemAccess', { keySystem: ks, config: found }));
                        else rej(DE('NotSupportedError', 'Unsupported keySystem or supportedConfigurations.'));
                    });
                });
            } catch (e) { return Promise.reject(e); }
        };
        Object.defineProperty(NP, 'requestMediaKeySystemAccess', { value: rmksa, writable: true, enumerable: true, configurable: true });
    }
    var MP = global.HTMLMediaElement && global.HTMLMediaElement.prototype;
    if (MP && !Object.prototype.hasOwnProperty.call(MP, 'setMediaKeys')) {
        var MK = new WeakMap();
        var mkg = function () { if (!(this instanceof global.HTMLMediaElement)) throw TE('Illegal invocation'); return MK.get(this) || null; };
        Object.defineProperty(mkg, 'name', { value: 'get mediaKeys' });
        Object.defineProperty(MP, 'mediaKeys', { get: mkg, enumerable: true, configurable: true });
        Object.defineProperty(MP, 'setMediaKeys', { writable: true, enumerable: true, configurable: true, value: function setMediaKeys(mediaKeys) {
            if (!(this instanceof global.HTMLMediaElement)) return Promise.reject(TE('Illegal invocation'));
            if (mediaKeys !== null && !(mediaKeys instanceof global.MediaKeys)) return Promise.reject(TE("Failed to execute 'setMediaKeys' on 'HTMLMediaElement': The provided value is not of type 'MediaKeys'."));
            MK.set(this, mediaKeys);
            return Promise.resolve(undefined);
        } });
        ['encrypted', 'waitingforkey'].forEach(function (t) {
            if (Object.prototype.hasOwnProperty.call(MP, 'on' + t)) return;
            var key = Symbol('on' + t);
            var g = function () { return this[key] || null; };
            var st = function (f) {
                var old = this[key];
                if (old && old.__emeL) this.removeEventListener(t, old.__emeL);
                if (typeof f === 'function') { var self = this, l = function (e) { return f.call(self, e); }; try { Object.defineProperty(f, '__emeL', { value: l, configurable: true }); } catch (e) { } this[key] = f; this.addEventListener(t, l); }
                else this[key] = null;
            };
            Object.defineProperty(g, 'name', { value: 'get on' + t });
            Object.defineProperty(st, 'name', { value: 'set on' + t });
            Object.defineProperty(MP, 'on' + t, { get: g, set: st, enumerable: true, configurable: true });
        });
    }
    var SMP = global.MediaKeyStatusMap && global.MediaKeyStatusMap.prototype;
    if (SMP) {
        var list = function (o) { if (!(o instanceof global.MediaKeyStatusMap)) throw TE('Illegal invocation'); return emeMapOf(o).map(function (e) { return [e[0].buffer.slice(0), e[1]]; }); };
        [['entries', function () { return list(this)[Symbol.iterator](); }], ['keys', function () { return list(this).map(function (e) { return e[0]; })[Symbol.iterator](); }],
         ['values', function () { return list(this).map(function (e) { return e[1]; })[Symbol.iterator](); }],
         ['forEach', function (cb, thisArg) { var self = this; list(this).forEach(function (e) { cb.call(thisArg, e[1], e[0], self); }); }]].forEach(function (m) {
            Object.defineProperty(m[1], 'name', { value: m[0] });
            Object.defineProperty(m[1], 'length', { value: m[0] === 'forEach' ? 1 : 0 });
            Object.defineProperty(SMP, m[0], { value: m[1], writable: true, enumerable: true, configurable: true });
        });
        Object.defineProperty(SMP, Symbol.iterator, { value: SMP.entries, writable: true, configurable: true });
    }
})();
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
/* (navigator.mediaSession: a window's, [SameObject]) */
if (win && R.made.MediaSession) navAttr('mediaSession', R.create('MediaSession', { playbackState: 'none', metadata: null }));
if (win && R.made.SpeechSynthesis && !Object.getOwnPropertyDescriptor(global, 'speechSynthesis')) {
    var synth = R.create('SpeechSynthesis', {});
    var sget = function () { return synth; };
    Object.defineProperty(sget, 'name', { value: 'get speechSynthesis' });
    Object.defineProperty(global, 'speechSynthesis', { get: sget, enumerable: true, configurable: true });
}
