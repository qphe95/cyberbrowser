/* webrtc_impl2.js - RTCPeerConnection and the rest of webrtc_impl.js's WebRTC. */

var AUDIO_CODECS = [
    { mimeType: 'audio/opus', clockRate: 48000, channels: 2, sdpFmtpLine: 'minptime=10;useinbandfec=1', payloadType: 111 },
    { mimeType: 'audio/red', clockRate: 48000, channels: 2, sdpFmtpLine: '111/111', payloadType: 63 },
    { mimeType: 'audio/G722', clockRate: 8000, channels: 1, payloadType: 9 },
    { mimeType: 'audio/PCMU', clockRate: 8000, channels: 1, payloadType: 0 },
    { mimeType: 'audio/PCMA', clockRate: 8000, channels: 1, payloadType: 8 },
    { mimeType: 'audio/CN', clockRate: 8000, channels: 1, payloadType: 13 },
    { mimeType: 'audio/telephone-event', clockRate: 48000, channels: 1, payloadType: 110 },
    { mimeType: 'audio/telephone-event', clockRate: 8000, channels: 1, payloadType: 126 }
];
var VIDEO_CODECS = [
    { mimeType: 'video/VP8', clockRate: 90000, payloadType: 96 },
    { mimeType: 'video/rtx', clockRate: 90000, sdpFmtpLine: 'apt=96', payloadType: 97 },
    { mimeType: 'video/VP9', clockRate: 90000, sdpFmtpLine: 'profile-id=0', payloadType: 98 },
    { mimeType: 'video/rtx', clockRate: 90000, sdpFmtpLine: 'apt=98', payloadType: 99 },
    { mimeType: 'video/H264', clockRate: 90000, sdpFmtpLine: 'level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f', payloadType: 102 },
    { mimeType: 'video/rtx', clockRate: 90000, sdpFmtpLine: 'apt=102', payloadType: 103 },
    { mimeType: 'video/AV1', clockRate: 90000, sdpFmtpLine: 'level-idx=5;profile=0;tier=0', payloadType: 45 },
    { mimeType: 'video/rtx', clockRate: 90000, sdpFmtpLine: 'apt=45', payloadType: 46 },
    { mimeType: 'video/red', clockRate: 90000, payloadType: 116 },
    { mimeType: 'video/ulpfec', clockRate: 90000, payloadType: 118 }
];
var HDR_EXT = { audio: ['urn:ietf:params:rtp-hdrext:ssrc-audio-level', 'http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time', 'http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01', 'urn:ietf:params:rtp-hdrext:sdes:mid'],
                video: ['urn:ietf:params:rtp-hdrext:toffset', 'http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time', 'urn:3gpp:video-orientation', 'http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01', 'urn:ietf:params:rtp-hdrext:sdes:mid', 'urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id', 'urn:ietf:params:rtp-hdrext:sdes:repaired-rtp-stream-id'] };
function codecCaps(kind) {
    return (kind === 'audio' ? AUDIO_CODECS : VIDEO_CODECS).map(function (c) {
        var o = { mimeType: c.mimeType, clockRate: c.clockRate };
        if (c.channels) o.channels = c.channels;
        if (c.sdpFmtpLine) o.sdpFmtpLine = c.sdpFmtpLine;
        return o;
    });
}
function capabilities(kind) {
    kind = String(kind);
    if (kind !== 'audio' && kind !== 'video') return null;
    return { codecs: codecCaps(kind), headerExtensions: HDR_EXT[kind].map(function (u) { return { uri: u, direction: 'sendrecv' }; }) };
}

/* ================================================================ the registry of this heap's connections */
var PCS = [];
function findPeer(ufrag) { for (var i = 0; i < PCS.length; i++) if (PCS[i].ufrag === ufrag && !PCS[i].closed) return PCS[i]; return null; }

/* ================================================================ transports */
function newTransports(pc) {
    var ice = R.create('RTCIceTransport', { role: 'unknown', component: 'rtp', state: 'new', gatheringState: 'new', pc: pc });
    var dtls = R.create('RTCDtlsTransport', { iceTransport: ice, state: 'new', pc: pc });
    return { ice: ice, dtls: dtls };
}
impl.RTCDtlsTransport = {
    getRemoteCertificates: function (self, a, s) { return s.state === 'connected' ? [new ArrayBuffer(32)] : []; }
};
impl.RTCIceTransport = {
    getLocalCandidate: function (self, a, s) { return s.local || null; },
    getRemoteCandidate: function (self, a, s) { return s.remote || null; },
    getSelectedCandidatePair: function (self, a, s) { return s.local && s.remote && s.state === 'connected' ? { local: s.local, remote: s.remote } : null; },
    getLocalParameters: function (self, a, s) { return s.pc.ufrag ? { usernameFragment: s.pc.ufrag, password: s.pc.pwd } : null; },
    getRemoteParameters: function (self, a, s) { return s.pc.remoteUfrag ? { usernameFragment: s.pc.remoteUfrag, password: s.pc.remotePwd || '' } : null; },
    getLocalCandidates: function (self, a, s) { return s.local ? [s.local] : []; },
    getRemoteCandidates: function (self, a, s) { return s.pc.remoteCandidates.slice(); }
};
/* (WebRTC ICE extension: an RTCIceTransport of its own, new RTCIceTransport(): gather, start, addRemoteCandidate, stop; two
 * of this heap whose parameters and candidates were exchanged connect to each other) */
(function () {
    var ALONE = [];
    var rnd = function (n) { var c = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/', o = ''; for (var i = 0; i < n; i++) o += c[Math.floor(Math.random() * 64)]; return o; };
    var ICE_CHARS = /^[A-Za-z0-9+\/]*$/;
    var base = impl.RTCIceTransport;
    var wrap = function (k, f) { var b = base[k]; base[k] = function (self, a, s) { return s.alone ? f(self, a, s) : b(self, a, s); }; };
    base.construct = function (self, a, s) {
        s.alone = true; s.self = self; s.role = null; s.component = 'rtp'; s.state = 'new'; s.gatheringState = 'new';
        s.ufrag = rnd(8); s.pwd = rnd(24); s.locals = []; s.remotes = []; s.remoteParams = null; s.closed = false; s.pair = null; s.started = false;
        ALONE.push(s);
    };
    var closed = function (s, m) { if (s.closed) throw DE('InvalidStateError', "Failed to execute '" + m + "' on 'RTCIceTransport': The RTCIceTransport is closed."); };
    var ev = function (t, type, cand) {
        if (type === 'icecandidate') fire(t, type, global.RTCPeerConnectionIceEvent, { candidate: cand });
        else fire(t, type);
    };
    var connect = function (s) {
        if (!s.started || !s.remotes.length || s.state !== 'checking') return;
        var peer = null;
        ALONE.forEach(function (o) { if (o !== s && !o.closed && s.remoteParams && o.ufrag === s.remoteParams.usernameFragment && o.remoteParams && o.remoteParams.usernameFragment === s.ufrag) peer = o; });
        if (!peer || !peer.started || !peer.remotes.length || !s.locals.length || !peer.locals.length) return;
        [s, peer].forEach(function (x) {
            if (x.connecting) return;
            x.connecting = true;
            task(function () {
                if (x.closed) return;
                x.pair = R.create('RTCIceCandidatePair', { local: x.locals[0], remote: x.remotes[0] });
                ev(x.self, 'selectedcandidatepairchange');
                x.state = 'connected';
                ev(x.self, 'statechange');
            });
        });
    };
    base.gather = function (self, a, s) {
        if (!s.alone) throw DE('InvalidStateError', 'This RTCIceTransport belongs to an RTCPeerConnection.');
        closed(s, 'gather');
        var o = a[0] === undefined || a[0] === null ? {} : a[0];
        if (!isObj(o)) throw TE("Failed to execute 'gather' on 'RTCIceTransport': The provided value is not of type 'RTCIceGatherOptions'.");
        var policy = o.gatherPolicy === undefined ? 'all' : String(o.gatherPolicy);
        if (policy !== 'all' && policy !== 'relay') throw TE("Failed to read the 'gatherPolicy' property: The provided value '" + policy + "' is not a valid enum value of type RTCIceTransportPolicy.");
        var servers = o.iceServers;
        if (servers === null || (servers !== undefined && (!isObj(servers) || typeof servers[Symbol.iterator] !== 'function')))
            throw TE("Failed to read the 'iceServers' property: The provided value cannot be converted to a sequence.");
        var turn = false;
        if (servers !== undefined) Array.from(servers).forEach(function (sv) {
            if (!isObj(sv) || sv.urls === undefined) throw TE("Failed to read the 'urls' property from 'RTCIceServer': Required member is undefined.");
            [].concat(typeof sv.urls === 'string' ? [sv.urls] : Array.from(sv.urls)).forEach(function (u) { if (/^turns?:/.test(String(u))) turn = true; });
        });
        if (s.gatheringState !== 'new') throw DE('InvalidStateError', "Failed to execute 'gather' on 'RTCIceTransport': gather() was already called.");
        s.gatheringState = 'gathering';
        task(function () {
            if (s.closed) return;
            if (policy === 'all') {
                var port = 10000 + Math.floor(Math.random() * 50000);
                var c = new global.RTCIceCandidate({ candidate: 'candidate:1 1 udp 2113937151 127.0.0.1 ' + port + ' typ host', sdpMid: '', sdpMLineIndex: 0, usernameFragment: s.ufrag });
                s.locals.push(c);
                ev(s.self, 'icecandidate', c);
            }
            task(function () {
                if (s.closed) return;
                ev(s.self, 'icecandidate', null);
                s.gatheringState = 'complete';
                ev(s.self, 'gatheringstatechange');
                connect(s);
            });
        });
    };
    base.start = function (self, a, s) {
        if (!s.alone) throw DE('InvalidStateError', 'This RTCIceTransport belongs to an RTCPeerConnection.');
        closed(s, 'start');
        var p = a[0] === undefined || a[0] === null ? {} : a[0];
        if (!isObj(p)) throw TE("Failed to execute 'start' on 'RTCIceTransport': The provided value is not of type 'RTCIceParameters'.");
        if (p.usernameFragment === undefined || p.password === undefined) throw TE("Failed to execute 'start' on 'RTCIceTransport': usernameFragment and password are required.");
        var uf = String(p.usernameFragment), pw = String(p.password);
        if (uf.length < 4 || uf.length > 256 || !ICE_CHARS.test(uf)) throw DE('SyntaxError', "Failed to execute 'start' on 'RTCIceTransport': The usernameFragment is invalid.");
        if (pw.length < 22 || pw.length > 256 || !ICE_CHARS.test(pw)) throw DE('SyntaxError', "Failed to execute 'start' on 'RTCIceTransport': The password is invalid.");
        var role = a[1] === undefined ? 'controlled' : String(a[1]);
        if (role !== 'controlled' && role !== 'controlling') throw TE("Failed to execute 'start' on 'RTCIceTransport': The provided value '" + role + "' is not a valid enum value of type RTCIceRole.");
        if (s.role !== null && s.role !== role) throw DE('InvalidStateError', "Failed to execute 'start' on 'RTCIceTransport': The role cannot change.");
        if (s.remoteParams && (s.remoteParams.usernameFragment !== uf || s.remoteParams.password !== pw)) { s.remotes = []; s.state = 'new'; s.pair = null; }
        s.role = role;
        s.remoteParams = { usernameFragment: uf, password: pw };
        s.started = true;
        if (s.remotes.length && s.state === 'new') s.state = 'checking';
        connect(s);
    };
    base.addRemoteCandidate = function (self, a, s) {
        if (!s.alone) throw DE('InvalidStateError', 'This RTCIceTransport belongs to an RTCPeerConnection.');
        closed(s, 'addRemoteCandidate');
        var c = a[0] === undefined || a[0] === null ? {} : a[0];
        var text = isObj(c) && c.candidate !== undefined ? String(c.candidate) : '';
        if (!/^candidate:\S+ \d+ (udp|tcp) \d+ \S+ \d+ typ \w+/i.test(text)) throw DE('OperationError', "Failed to execute 'addRemoteCandidate' on 'RTCIceTransport': The candidate is invalid.");
        var cand = global.RTCIceCandidate && c instanceof global.RTCIceCandidate ? c : new global.RTCIceCandidate({ candidate: text, sdpMid: c.sdpMid === undefined ? '' : c.sdpMid });
        s.remotes.push(cand);
        if (s.started && s.state === 'new') s.state = 'checking';
        connect(s);
    };
    base.stop = function (self, a, s) {
        if (!s.alone) return;
        if (s.closed) return;
        s.closed = true; s.state = 'closed'; s.pair = null;
        var i = ALONE.indexOf(s);
        if (i >= 0) ALONE.splice(i, 1);
    };
    wrap('getSelectedCandidatePair', function (self, a, s) { return s.closed ? null : s.pair; });
    wrap('getLocalParameters', function (self, a, s) { return { usernameFragment: s.ufrag, password: s.pwd }; });
    wrap('getRemoteParameters', function (self, a, s) { return s.remoteParams ? { usernameFragment: s.remoteParams.usernameFragment, password: s.remoteParams.password } : null; });
    wrap('getLocalCandidates', function (self, a, s) { return s.locals.slice(); });
    wrap('getRemoteCandidates', function (self, a, s) { return s.remotes.slice(); });
})();
impl.RTCSctpTransport = {};
function setTransportState(t, st) {
    var s = slots(t);
    if (s.state === st) return;
    s.state = st;
    fire(t, 'statechange');
}

/* ================================================================ senders, receivers, transceivers */
var tidCounter = 1;
function newSender(pc, kind, track) {
    var snd = R.create('RTCRtpSender', { pc: pc, kind: kind, track: track || null, transport: null, streams: [], encodings: null, lastParams: null });
    var ss = slots(snd);
    ss.encodings = [{ active: true }];
    if (kind === 'video') ss.encodings[0].scaleResolutionDownBy = 1;
    if (kind === 'audio') ss.dtmf = R.create('RTCDTMFSender', { sender: ss, toneBuffer: '', canInsertDTMF: false });
    return snd;
}
function newReceiver(pc, kind) {
    var track = newTrack(kind, { remote: true, muted: true });
    var r = R.create('RTCRtpReceiver', { pc: pc, kind: kind, track: track, transport: null, jitterBufferTarget: null });
    slots(track).recv = slots(r);
    return r;
}
function newTransceiver(pc, kind, track, init) {
    var tr = R.create('RTCRtpTransceiver', { pc: pc, kind: kind, mid: null, direction: init && init.direction ? init.direction : 'sendrecv', currentDirection: null, stopped: false, stopping: false });
    var ts = slots(tr);
    ts.sender = newSender(pc, kind, track);
    ts.receiver = newReceiver(pc, kind);
    ts.codecPrefs = null;
    slots(ts.sender).transceiver = ts;
    slots(ts.receiver).transceiver = ts;
    if (init && init.streams) slots(ts.sender).streams = init.streams.slice();
    if (init && init.sendEncodings) slots(ts.sender).encodings = init.sendEncodings;
    pc.transceivers.push(tr);
    return tr;
}
var DIRS = ['sendrecv', 'sendonly', 'recvonly', 'inactive', 'stopped'];
impl.RTCRtpTransceiver = {
    get_sender: function (self, s) { return s.sender; },
    get_receiver: function (self, s) { return s.receiver; },
    get_direction: function (self, s) { return s.stopping || s.stopped ? 'stopped' : s.direction; },
    set_direction: function (self, v, s) {
        var d = String(v);
        if (DIRS.indexOf(d) < 0) return;
        if (d === 'stopped') throw TE("Failed to set the 'direction' property: The direction 'stopped' can't be set.");
        if (s.pc.closed) throw DE('InvalidStateError', 'The peer connection is closed.');
        if (s.stopping || s.stopped) throw DE('InvalidStateError', 'The transceiver is stopped.');
        if (d === s.direction) return;
        s.direction = d;
        updateNegotiationNeeded(s.pc);
    },
    get_currentDirection: function (self, s) { return s.stopped ? 'stopped' : s.currentDirection; },
    stop: function (self, a, s) {
        if (s.pc.closed) throw DE('InvalidStateError', 'The peer connection is closed.');
        if (s.stopping || s.stopped) return;
        s.stopping = true;
        var rs = slots(s.receiver), tk = slots(rs.track);
        if (tk.readyState !== 'ended') { tk.readyState = 'ended'; }
        slots(s.sender).track = slots(s.sender).track;
        updateNegotiationNeeded(s.pc);
    },
    setCodecPreferences: function (self, a, s) {
        var list = a[0];
        if (!isObj(list) || typeof list[Symbol.iterator] !== 'function') throw TE("Failed to execute 'setCodecPreferences': parameter 1 is not a sequence.");
        var codecs = Array.from(list);
        if (!codecs.length) { s.codecPrefs = null; return; }
        var caps = codecCaps(s.kind);
        var media = codecs.filter(function (c) { return !/\/(rtx|red|ulpfec|flexfec-03)$/i.test(String(c.mimeType)); });
        codecs.forEach(function (c) {
            if (!isObj(c) || c.mimeType === undefined || c.clockRate === undefined) throw TE('A codec is missing its mimeType or clockRate.');
            var hit = caps.some(function (k) {
                return k.mimeType.toLowerCase() === String(c.mimeType).toLowerCase() && k.clockRate === Number(c.clockRate) &&
                    (k.channels === undefined ? c.channels === undefined || c.channels === 1 && s.kind === 'audio' && false : Number(c.channels) === k.channels) &&
                    (k.sdpFmtpLine === undefined ? c.sdpFmtpLine === undefined : String(c.sdpFmtpLine) === k.sdpFmtpLine);
            });
            if (!hit) throw DE('InvalidModificationError', 'The codec ' + c.mimeType + ' is not one this transceiver supports.');
        });
        if (!media.length) throw DE('InvalidModificationError', 'Only resiliency codecs were given.');
        s.codecPrefs = codecs;
    }
};
function encodingCheck(list, kind) {
    var rids = {};
    list.forEach(function (e, i) {
        if (e.rid !== undefined) {
            var rid = String(e.rid);
            if (!/^[a-zA-Z0-9]{1,16}$/.test(rid)) throw TE('The rid "' + rid + '" is invalid.');
            if (rids[rid]) throw TE('The rid "' + rid + '" is duplicated.');
            rids[rid] = 1;
        } else if (list.length > 1) throw TE('Each simulcast encoding needs a rid.');
        if (e.scaleResolutionDownBy !== undefined) {
            if (kind === 'audio') { delete e.scaleResolutionDownBy; }
            else if (!(Number(e.scaleResolutionDownBy) >= 1)) throw new RangeError('scaleResolutionDownBy is less than 1.');
        }
        if (e.maxFramerate !== undefined && !(Number(e.maxFramerate) >= 0)) throw new RangeError('maxFramerate is negative.');
        if (e.maxBitrate !== undefined) e.maxBitrate = Number(e.maxBitrate) >>> 0;
        if (e.priority !== undefined && ['very-low', 'low', 'medium', 'high'].indexOf(String(e.priority)) < 0) throw TE('The priority is invalid.');
        void i;
    });
}
/* (an encoding's codec: one of list, by MIME type (any case), clock rate, channels and fmtp line where it says them) */
function codecIn(c, list) {
    if (!c || typeof c !== 'object') return false;
    var mt = String(c.mimeType || '').toLowerCase();
    return (list || []).some(function (x) {
        return String(x.mimeType).toLowerCase() === mt && (c.clockRate === undefined || Number(c.clockRate) === x.clockRate) &&
               (c.channels === undefined || Number(c.channels) === (x.channels || 1)) && (c.sdpFmtpLine === undefined || String(c.sdpFmtpLine) === (x.sdpFmtpLine || ''));
    });
}
function normEncodings(list, kind) {
    var out = Array.from(list).map(function (e) {
        var o = {};
        Object.keys(e || {}).forEach(function (k) { o[k] = e[k]; });
        if (o.active === undefined) o.active = true; else o.active = !!o.active;
        if (kind === 'video' && o.scaleResolutionDownBy === undefined) o.scaleResolutionDownBy = 1;
        return o;
    });
    encodingCheck(out, kind);
    out.forEach(function (o) { if (o.codec !== undefined && !codecIn(o.codec, codecCaps(kind))) throw DE('OperationError', 'The codec of an encoding is not supported.'); });
    if (kind === 'video' && out.length > 1) {
        /* (simulcast: each layer half the one after it, by default) */
        var n = out.length;
        out.forEach(function (o, i) { if (!list[i] || list[i].scaleResolutionDownBy === undefined) o.scaleResolutionDownBy = Math.pow(2, n - 1 - i); });
    }
    return out;
}
impl.RTCRtpSender = {
    get_track: function (self, s) { return s.track; },
    get_transport: function (self, s) { return s.transport; },
    get_dtmf: function (self, s) { return s.dtmf || null; },
    static_getCapabilities: function (a) { return capabilities(a[0]); },
    getParameters: function (self, a, s) {
        var tid = 't' + (tidCounter++);
        var codecs = s.transceiver && s.transceiver.negotiatedCodecs ? s.transceiver.negotiatedCodecs : [];
        var p = { transactionId: tid, encodings: s.encodings.map(function (e) { var o = {}; Object.keys(e).forEach(function (k) { o[k] = e[k]; }); return o; }),
                  headerExtensions: [], rtcp: { cname: s.pc.cname, reducedSize: true }, codecs: codecs.map(function (c) { return Object.assign({}, c); }) };
        if (s.kind === 'audio') p.encodings.forEach(function (e) { delete e.scaleResolutionDownBy; });
        /* (a codec negotiated away: no longer the encoding's) */
        if (codecs.length) p.encodings.forEach(function (e) { if (e.codec !== undefined && !codecIn(e.codec, codecs)) delete e.codec; });
        /* (what setParameters compares with: a copy, the page free to change the one it got) */
        var kept = JSON.parse(JSON.stringify(p));
        s.lastParams = kept;
        task(function () { if (s.lastParams === kept) s.lastParams = null; });
        return p;
    },
    setParameters: function (self, a, s) {
        var p = a[0];
        if (!isObj(p)) return Promise.reject(TE("Failed to execute 'setParameters': parameter 1 is not an object."));
        if (s.pc.closed) return Promise.reject(DE('InvalidStateError', 'The peer connection is closed.'));
        if (s.transceiver && (s.transceiver.stopping || s.transceiver.stopped)) return Promise.reject(DE('InvalidStateError', 'The transceiver is stopped.'));
        if (p.transactionId === undefined) return Promise.reject(TE("Failed to execute 'setParameters': required member transactionId is undefined."));
        var last = s.lastParams;
        if (!last) return Promise.reject(DE('InvalidStateError', 'getParameters() was not called first.'));
        if (p.transactionId !== last.transactionId) return Promise.reject(DE('InvalidModificationError', 'The transactionId is stale.'));
        if (!isObj(p.encodings) || p.encodings.length !== last.encodings.length) return Promise.reject(DE('InvalidModificationError', 'The number of encodings changed.'));
        for (var i = 0; i < p.encodings.length; i++) if (p.encodings[i].rid !== last.encodings[i].rid) return Promise.reject(DE('InvalidModificationError', 'A rid changed.'));
        if (p.rtcp && last.rtcp && (p.rtcp.cname !== last.rtcp.cname || p.rtcp.reducedSize !== last.rtcp.reducedSize)) return Promise.reject(DE('InvalidModificationError', 'rtcp changed.'));
        if (p.codecs === undefined && last.codecs.length) return Promise.reject(DE('InvalidModificationError', 'codecs changed.'));
        if (p.codecs !== undefined && JSON.stringify(p.codecs) !== JSON.stringify(last.codecs)) return Promise.reject(DE('InvalidModificationError', 'codecs changed.'));
        if (p.headerExtensions !== undefined && JSON.stringify(p.headerExtensions) !== JSON.stringify(last.headerExtensions)) return Promise.reject(DE('InvalidModificationError', 'headerExtensions changed.'));
        try { encodingCheck(p.encodings.map(function (e) { return Object.assign({}, e); }), s.kind); }
        catch (e) { return Promise.reject(e); }
        /* (a codec chosen: one negotiated, or before negotiation one of those it may use) */
        var cl = s.transceiver && s.transceiver.negotiatedCodecs && s.transceiver.negotiatedCodecs.length ? s.transceiver.negotiatedCodecs : codecCaps(s.kind);
        if (s.transceiver && s.transceiver.codecPrefs && s.transceiver.codecPrefs.length && !(s.transceiver.negotiatedCodecs && s.transceiver.negotiatedCodecs.length)) cl = s.transceiver.codecPrefs;
        for (var ci = 0; ci < p.encodings.length; ci++) if (p.encodings[ci].codec !== undefined && !codecIn(p.encodings[ci].codec, cl)) return Promise.reject(DE('InvalidModificationError', 'The codec is not one that can be used.'));
        s.encodings = p.encodings.map(function (e) { var o = Object.assign({}, e); if (s.kind === 'video' && o.scaleResolutionDownBy === undefined) o.scaleResolutionDownBy = 1; return o; });
        s.lastParams = null;
        return Promise.resolve(undefined);
    },
    replaceTrack: function (self, a, s) {
        var t = a[0];
        if (t !== null && t !== undefined && (!slots(t) || slots(t).kind === undefined)) return Promise.reject(TE("Failed to execute 'replaceTrack': parameter 1 is not of type 'MediaStreamTrack'."));
        if (t && slots(t).kind !== s.kind) return Promise.reject(TE("The track's kind is not the sender's."));
        if (s.pc.closed) return Promise.reject(DE('InvalidStateError', 'The peer connection is closed.'));
        if (s.transceiver && (s.transceiver.stopping || s.transceiver.stopped)) return Promise.reject(DE('InvalidStateError', 'The transceiver is stopped.'));
        return chain(s.pc, function () { s.track = t || null; });
    },
    setStreams: function (self, a, s) {
        if (s.pc.closed) throw DE('InvalidStateError', 'The peer connection is closed.');
        s.streams = a.slice();
        updateNegotiationNeeded(s.pc);
    },
    getStats: function (self, a, s) { return s.pc.self.getStats(s.track); }
};
impl.RTCRtpReceiver = {
    get_track: function (self, s) { return s.track; },
    get_transport: function (self, s) { return s.transport; },
    get_jitterBufferTarget: function (self, s) { return s.jitterBufferTarget; },
    set_jitterBufferTarget: function (self, v, s) {
        if (v === null) { s.jitterBufferTarget = null; return; }
        var x = Number(v);
        if (!(x >= 0 && x <= 4000)) throw new RangeError('jitterBufferTarget is outside [0, 4000].');
        s.jitterBufferTarget = x;
    },
    static_getCapabilities: function (a) { return capabilities(a[0]); },
    getParameters: function (self, a, s) {
        var codecs = s.transceiver && s.transceiver.negotiatedCodecs ? s.transceiver.negotiatedCodecs : [];
        return { headerExtensions: [], rtcp: { cname: '', reducedSize: true }, codecs: codecs.map(function (c) { return Object.assign({}, c); }) };
    },
    getContributingSources: function () { return []; },
    getSynchronizationSources: function () { return []; },
    getStats: function (self, a, s) { return s.pc.self.getStats(s.track); }
};
impl.RTCDTMFSender = {
    get_toneBuffer: function (self, s) { return s.toneBuffer; },
    get_canInsertDTMF: function (self, s) {
        var ts = s.sender.transceiver;
        return !!(ts && !ts.stopped && !ts.stopping && ts.currentDirection && /send/.test(ts.currentDirection) && s.sender.track);
    },
    insertDTMF: function (self, a, s) {
        var tones = String(a[0]);
        var ts = s.sender.transceiver;
        if (!ts || ts.stopped || ts.stopping || !s.sender.track) throw DE('InvalidStateError', 'The sender cannot send DTMF.');
        if (!/^[0-9A-Da-d#*,]*$/.test(tones)) throw DE('InvalidCharacterError', 'The tones are invalid.');
        if (!ts.currentDirection || !/send/.test(ts.currentDirection)) throw DE('InvalidStateError', 'The transceiver is not sending.');
        var dur = a[1] === undefined ? 100 : Math.max(40, Math.min(6000, Number(a[1]) >>> 0));
        var gap = a[2] === undefined ? 70 : Math.max(30, Number(a[2]) >>> 0);
        s.toneBuffer = tones.toUpperCase();
        var run = s.run = {};
        var next = function () {
            if (s.run !== run) return;
            if (!s.toneBuffer) { fire(self, 'tonechange', global.RTCDTMFToneChangeEvent, { tone: '' }); return; }
            var t = s.toneBuffer[0];
            s.toneBuffer = s.toneBuffer.slice(1);
            fire(self, 'tonechange', global.RTCDTMFToneChangeEvent, { tone: t });
            global.setTimeout(next, t === ',' ? 2000 : dur + gap);
        };
        task(next);
    }
};

/* ================================================================ data channels */
function byteLen(d) {
    if (typeof d === 'string') return new global.TextEncoder().encode(d).length;
    var tg = d !== null && typeof d === 'object' ? Object.prototype.toString.call(d) : '';
    if (tg === '[object Blob]' || tg === '[object File]') return d.size;
    if (tg === '[object ArrayBuffer]') return d.byteLength;
    if (ArrayBuffer.isView(d)) return d.byteLength;
    return -1;
}
function newChannel(pc, label, o) {
    var ch = R.create('RTCDataChannel', {
        pc: pc, label: label, ordered: o.ordered === undefined ? true : !!o.ordered,
        maxPacketLifeTime: o.maxPacketLifeTime === undefined ? null : o.maxPacketLifeTime, maxRetransmits: o.maxRetransmits === undefined ? null : o.maxRetransmits,
        protocol: o.protocol === undefined ? '' : String(o.protocol), negotiated: !!o.negotiated, id: o.id === undefined ? null : o.id,
        readyState: 'connecting', bufferedAmount: 0, bufferedAmountLowThreshold: 0, binaryType: 'arraybuffer', priority: o.priority === undefined ? 'low' : String(o.priority)
    });
    var cs = slots(ch);
    cs.self = ch;
    pc.channels.push(ch);
    return ch;
}
impl.RTCDataChannel = {
    get_binaryType: function (self, s) { return s.binaryType; },
    set_binaryType: function (self, v, s) {
        var t = String(v);
        if (t !== 'blob' && t !== 'arraybuffer') return;   /* (an enumerated attribute: a value of none of its keywords ignored) */
        s.binaryType = t;
    },
    set_bufferedAmountLowThreshold: function (self, v, s) { s.bufferedAmountLowThreshold = Number(v) >>> 0; },
    send: function (self, a, s) {
        var d = a[0];
        if (s.readyState !== 'open') throw DE('InvalidStateError', "The data channel's readyState is not 'open'.");
        var n = byteLen(d);
        if (n < 0) d = String(d), n = byteLen(d);
        var max = s.pc.sctpMax || 262144;
        if (n > max) throw TE('The message is larger than the maximum message size.');
        s.bufferedAmount += n;
        var peerCh = s.remote;
        var payload, dtag = Object.prototype.toString.call(d);
        /* (by brand: a worker it was transferred to sends its own realm's) */
        if (typeof d === 'string') payload = d;
        else if (dtag === '[object Blob]' || dtag === '[object File]') payload = d;
        else if (dtag === '[object ArrayBuffer]') payload = new Uint8Array(d).slice().buffer;
        else payload = new Uint8Array(d.buffer, d.byteOffset, d.byteLength).slice().buffer;
        var before = s.bufferedAmount;
        task(function () {
            var deliver = function (data) {
                /* (sent: off the sender's buffer before the other end has it) */
                var old = s.bufferedAmount;
                s.bufferedAmount = Math.max(0, s.bufferedAmount - n);
                if (old > s.bufferedAmountLowThreshold && s.bufferedAmount <= s.bufferedAmountLowThreshold) fire(self, 'bufferedamountlow');
                var rs = peerCh ? slots(peerCh) : null;
                if (rs && rs.readyState === 'open') {
                    /* (in the realm the channel was transferred to, if it was: that realm's Blob, ArrayBuffer, event) */
                    var RG = peerCh[Symbol.for('cyber.dcRealm')] || global;
                    var v = data;
                    if (typeof v !== 'string') {
                        var isBlob = /^\[object (Blob|File)\]$/.test(Object.prototype.toString.call(v));
                        if (rs.binaryType === 'blob') {
                            /* (another realm's Blob: its bytes first, that realm's Blob of them then) */
                            if (isBlob && !(v instanceof RG.Blob)) { v.arrayBuffer().then(function (b) { if (rs.readyState === 'open') fire(peerCh, 'message', RG.MessageEvent || global.MessageEvent, { data: new RG.Blob([b], { type: data.type }) }); }); return; }
                            if (!isBlob) v = new RG.Blob([v]);
                        }
                        else if (!(v instanceof RG.ArrayBuffer)) { var ab = new RG.ArrayBuffer(v.byteLength); new RG.Uint8Array(ab).set(new Uint8Array(v)); v = ab; }
                    }
                    fire(peerCh, 'message', RG.MessageEvent || global.MessageEvent, { data: v });
                }
            };
            if (typeof payload !== 'string' && /^\[object (Blob|File)\]$/.test(Object.prototype.toString.call(payload)) && peerCh && slots(peerCh).binaryType === 'arraybuffer') payload.arrayBuffer().then(deliver);
            else deliver(payload);
        });
        void before;
    },
    close: function (self, a, s) { closeChannel(s, true); }
};
function closeChannel(s, both) {
    if (s.readyState === 'closing' || s.readyState === 'closed') return;
    s.readyState = 'closing';
    var other = s.remote ? slots(s.remote) : null;
    task(function () {
        if (other && both && other.readyState === 'open') { other.readyState = 'closing'; fire(other.self, 'closing'); }
        task(function () {
            s.readyState = 'closed';
            s.pc.closedChannels = (s.pc.closedChannels || 0) + 1;
            fire(s.self, 'close');
            if (other && both && other.readyState !== 'closed') { other.readyState = 'closed'; other.pc.closedChannels = (other.pc.closedChannels || 0) + 1; fire(other.self, 'close'); }
        });
    });
}
/* (a channel transferable only until the task that gave it out ends: webrtc-extensions [[IsTransferable]]) */
function noTransferSoon(c) { global.queueMicrotask(function () { try { c[Symbol.for('cyber.dcNoTransfer')] = true; } catch (e) { } }); }
/* (a channel being transferred to a worker: its open event waits until the worker has it, platform_api.js) */
function fireOpen(c) {
    if (c[Symbol.for('cyber.dcHold')]) { c[Symbol.for('cyber.dcOpenPending')] = true; return; }
    fire(c, 'open');
}
function openChannel(cs) {
    if (cs.readyState !== 'connecting') return;
    cs.readyState = 'open';
    cs.pc.openedChannels = (cs.pc.openedChannels || 0) + 1;
    fireOpen(cs.self);
}
function allocId(pc, cs) {
    if (cs.id !== null) return;
    var start = pc.dtlsRole === 'client' ? 0 : 1;
    for (var i = start; i < 65535; i += 2) {
        if (!pc.channels.some(function (c) { var x = slots(c); return x.id === i && x.readyState !== 'closed'; })) { cs.id = i; return; }
    }
}
/* (the association up: channels get ids, and pair with the peer's) */
function sctpUp(pc) {
    var peer = pc.peer;
    pc.channels.forEach(function (c) { allocId(pc, slots(c)); });
    pc.channels.forEach(function (c) {
        var cs = slots(c);
        if (cs.readyState !== 'connecting' || cs.remote) return;
        if (cs.negotiated) {
            var match = peer ? peer.channels.filter(function (x) { var y = slots(x); return y.negotiated && y.id === cs.id && !y.remote; })[0] : null;
            if (match) {
                cs.remote = match; slots(match).remote = c;
                task(function () { openChannel(cs); openChannel(slots(match)); });
            }
            return;
        }
        if (!peer) return;
        /* (in-band: the peer's datachannel event, then open on both sides) */
        var rc = newChannel(peer, cs.label, { ordered: cs.ordered, maxPacketLifeTime: cs.maxPacketLifeTime === null ? undefined : cs.maxPacketLifeTime,
            maxRetransmits: cs.maxRetransmits === null ? undefined : cs.maxRetransmits, protocol: cs.protocol, negotiated: false, id: cs.id, priority: cs.priority });
        cs.remote = rc; slots(rc).remote = c;
        task(function () {
            if (pc.closed || peer.closed) return;
            openChannel(cs);
            var rs = slots(rc);
            rs.readyState = 'open';
            peer.openedChannels = (peer.openedChannels || 0) + 1;
            fire(peer.self, 'datachannel', global.RTCDataChannelEvent, { channel: rc });
            noTransferSoon(rc);
            fireOpen(rc);
        });
    });
}

/* ================================================================ SDP */
function dirOf(t) { var s = slots(t); return s.stopping || s.stopped ? 'inactive' : s.direction; }
function codecsFor(ts) {
    var all = ts.kind === 'audio' ? AUDIO_CODECS : VIDEO_CODECS;
    if (!ts.codecPrefs) return all;
    var out = [];
    ts.codecPrefs.forEach(function (p) {
        all.forEach(function (c) {
            if (c.mimeType.toLowerCase() === String(p.mimeType).toLowerCase() && c.clockRate === Number(p.clockRate) &&
                (c.sdpFmtpLine || '') === (p.sdpFmtpLine === undefined ? (c.sdpFmtpLine || '') : String(p.sdpFmtpLine)) && out.indexOf(c) < 0) out.push(c);
        });
    });
    return out.length ? out : all;
}
function mediaSection(pc, t, type, remoteM) {
    var ts = slots(t), ss = slots(ts.sender);
    var lines = [], codecs = remoteM ? remoteM.codecs.map(function (pt) { return findCodec(ts.kind, pt); }).filter(Boolean) : codecsFor(ts);
    if (!codecs.length) codecs = codecsFor(ts);
    var port = ts.stopping || ts.stopped ? 0 : 9;
    lines.push('m=' + ts.kind + ' ' + port + ' UDP/TLS/RTP/SAVPF ' + codecs.map(function (c) { return c.payloadType; }).join(' '));
    lines.push('c=IN IP4 0.0.0.0');
    lines.push('a=rtcp:9 IN IP4 0.0.0.0');
    lines.push('a=ice-ufrag:' + pc.ufrag);
    lines.push('a=ice-pwd:' + pc.pwd);
    lines.push('a=ice-options:trickle');
    lines.push('a=fingerprint:sha-256 ' + pc.fingerprint);
    lines.push('a=setup:' + (type === 'offer' ? 'actpass' : 'active'));
    lines.push('a=mid:' + ts.pendingMid);
    HDR_EXT[ts.kind].forEach(function (u, i) { lines.push('a=extmap:' + (i + 1) + ' ' + u); });
    var dir = dirOf(t);
    if (type === 'answer' && remoteM) dir = answerDir(remoteM.direction, dir);
    lines.push('a=' + dir);
    if (ss.track && /send/.test(dir)) {
        var sids = ss.streams.length ? ss.streams.map(function (m) { return slots(m).id; }) : ['-'];
        sids.forEach(function (sid) { lines.push('a=msid:' + sid + ' ' + slots(ss.track).id); });
    }
    lines.push('a=rtcp-mux');
    if (ts.kind === 'video') lines.push('a=rtcp-rsize');
    codecs.forEach(function (c) {
        var name = c.mimeType.split('/')[1];
        lines.push('a=rtpmap:' + c.payloadType + ' ' + name + '/' + c.clockRate + (c.channels > 1 ? '/' + c.channels : ''));
        if (ts.kind === 'video' && !/rtx|red|ulpfec/.test(name)) { lines.push('a=rtcp-fb:' + c.payloadType + ' goog-remb'); lines.push('a=rtcp-fb:' + c.payloadType + ' transport-cc'); lines.push('a=rtcp-fb:' + c.payloadType + ' ccm fir'); lines.push('a=rtcp-fb:' + c.payloadType + ' nack'); lines.push('a=rtcp-fb:' + c.payloadType + ' nack pli'); }
        if (c.sdpFmtpLine) lines.push('a=fmtp:' + c.payloadType + ' ' + c.sdpFmtpLine);
    });
    if (ss.encodings.length > 1 && type === 'offer') {
        ss.encodings.forEach(function (e) { lines.push('a=rid:' + e.rid + ' send'); });
        lines.push('a=simulcast:send ' + ss.encodings.map(function (e) { return e.rid; }).join(';'));
    }
    if (ss.track && /send/.test(dir)) {
        if (!ss.ssrc) ss.ssrc = 1 + Math.floor(Math.random() * 0xfffffffe);
        lines.push('a=ssrc:' + ss.ssrc + ' cname:' + pc.cname);
        lines.push('a=ssrc:' + ss.ssrc + ' msid:' + (ss.streams.length ? slots(ss.streams[0]).id : '-') + ' ' + slots(ss.track).id);
    }
    return lines;
}
function findCodec(kind, pt) { var l = kind === 'audio' ? AUDIO_CODECS : VIDEO_CODECS; for (var i = 0; i < l.length; i++) if (l[i].payloadType === pt) return l[i]; return null; }
function answerDir(offered, mine) {
    var offerSend = /send/.test(offered), offerRecv = /recv/.test(offered);
    var mySend = /send/.test(mine), myRecv = /recv/.test(mine);
    var s = mySend && offerRecv, r = myRecv && offerSend;
    return s && r ? 'sendrecv' : s ? 'sendonly' : r ? 'recvonly' : 'inactive';
}
function appSection(pc, type, mid) {
    return ['m=application 9 UDP/DTLS/SCTP webrtc-datachannel', 'c=IN IP4 0.0.0.0', 'a=ice-ufrag:' + pc.ufrag, 'a=ice-pwd:' + pc.pwd,
            'a=ice-options:trickle', 'a=fingerprint:sha-256 ' + pc.fingerprint, 'a=setup:' + (type === 'offer' ? 'actpass' : 'active'),
            'a=mid:' + mid, 'a=sctp-port:5000', 'a=max-message-size:262144'];
}
function buildSdp(pc, type, remote) {
    pc.sdpVersion++;
    var mids = [], body = [];
    if (type === 'answer' && remote) {
        remote.media.forEach(function (m) {
            if (m.kind === 'application') { mids.push(m.mid); body = body.concat(appSection(pc, type, m.mid)); return; }
            var t = pc.transceivers.filter(function (x) { return slots(x).pendingMid === m.mid || slots(x).mid === m.mid; })[0];
            if (!t) return;
            if (m.port === 0) { body = body.concat(['m=' + m.kind + ' 0 UDP/TLS/RTP/SAVPF ' + (m.codecs[0] === undefined ? 0 : m.codecs[0]), 'c=IN IP4 0.0.0.0', 'a=mid:' + m.mid, 'a=inactive']); return; }
            mids.push(m.mid);
            body = body.concat(mediaSection(pc, t, type, m));
        });
    } else {
        var used = {};
        pc.transceivers.forEach(function (t) { var ts = slots(t); if (ts.mid !== null) used[ts.mid] = 1; });
        var next = 0;
        var freshMid = function () { while (used[String(next)]) next++; used[String(next)] = 1; return String(next); };
        /* (m-lines in order: the ones negotiated before keep their place) */
        var order = pc.mlineOrder.slice();
        pc.transceivers.forEach(function (t) { if (order.indexOf(t) < 0 && !slots(t).stopped) order.push(t); });
        var dataAt = pc.dataMline;
        var hasData = pc.channels.length > 0 || pc.dataMid !== null;
        order.forEach(function (t, i) {
            if (hasData && dataAt === i) { mids.push(pc.dataMid); body = body.concat(appSection(pc, type, pc.dataMid)); }
            var ts = slots(t);
            if (ts.stopped && ts.mid === null) return;
            if (!ts.pendingMid) ts.pendingMid = ts.mid !== null ? ts.mid : freshMid();
            if (!ts.stopped) mids.push(ts.pendingMid);
            if (ts.stopped) { body = body.concat(['m=' + ts.kind + ' 0 UDP/TLS/RTP/SAVPF 0', 'c=IN IP4 0.0.0.0', 'a=mid:' + ts.pendingMid, 'a=inactive']); return; }
            body = body.concat(mediaSection(pc, t, type, null));
        });
        if (hasData && (dataAt === null || dataAt >= order.length)) {
            if (pc.dataMid === null) pc.pendingDataMid = pc.pendingDataMid || freshMid();
            var dm = pc.dataMid !== null ? pc.dataMid : pc.pendingDataMid;
            mids.push(dm);
            body = body.concat(appSection(pc, type, dm));
        }
    }
    var head = ['v=0', 'o=- ' + pc.sessionId + ' ' + pc.sdpVersion + ' IN IP4 127.0.0.1', 's=-', 't=0 0'];
    if (mids.length) head.push('a=group:BUNDLE ' + mids.join(' '));
    head.push('a=extmap-allow-mixed');
    head.push('a=msid-semantic: WMS');
    return head.concat(body).join('\r\n') + '\r\n';
}
function parseSdp(sdp) {
    var lines = String(sdp).split(/\r?\n/).filter(function (l) { return l.length; });
    if (!lines.length || lines[0] !== 'v=0') return null;
    var out = { media: [], ufrag: null, pwd: null, fingerprint: null, trickle: false, setup: null, bundle: [] };
    var cur = null;
    for (var i = 0; i < lines.length; i++) {
        var l = lines[i];
        if (!/^[a-z]=/.test(l)) return null;
        if (l.indexOf('m=') === 0) {
            var p = l.slice(2).split(' ');
            if (p.length < 3) return null;
            cur = { kind: p[0], port: Number(p[1]), proto: p[2], codecs: p.slice(3).map(Number), mid: null, direction: 'sendrecv', msids: [], ufrag: null, rids: [], simulcast: null, candidates: [] };
            out.media.push(cur);
            continue;
        }
        var t = cur || out;
        var m;
        if ((m = /^a=ice-ufrag:(.*)$/.exec(l))) { t.ufrag = m[1]; if (!out.ufrag) out.ufrag = m[1]; }
        else if ((m = /^a=ice-pwd:(.*)$/.exec(l))) { if (!out.pwd) out.pwd = m[1]; }
        else if ((m = /^a=fingerprint:(.*)$/.exec(l))) { if (!out.fingerprint) out.fingerprint = m[1]; }
        else if ((m = /^a=setup:(.*)$/.exec(l))) { if (!out.setup) out.setup = m[1]; }
        else if (/^a=ice-options:.*trickle/.test(l)) out.trickle = true;
        else if ((m = /^a=group:BUNDLE (.*)$/.exec(l))) out.bundle = m[1].split(' ');
        else if (cur && (m = /^a=mid:(.*)$/.exec(l))) cur.mid = m[1];
        else if (cur && (m = /^a=(sendrecv|sendonly|recvonly|inactive)$/.exec(l))) cur.direction = m[1];
        else if (cur && (m = /^a=msid:(\S+) (\S+)/.exec(l))) cur.msids.push({ stream: m[1], track: m[2] });
        else if (cur && (m = /^a=rid:(\S+) (send|recv)/.exec(l))) cur.rids.push({ rid: m[1], dir: m[2] });
        else if (cur && (m = /^a=simulcast:(.*)$/.exec(l))) cur.simulcast = m[1];
        else if (cur && (m = /^a=(candidate:.*)$/.exec(l))) cur.candidates.push(m[1]);
    }
    for (var k = 0; k < out.media.length; k++) if (out.media[k].mid === null) out.media[k].mid = String(k);
    return out;
}
