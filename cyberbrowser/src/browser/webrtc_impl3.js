/* webrtc_impl3.js - RTCPeerConnection, its stats, and webrtc.js's install. */

function chain(pc, fn) {
    if (pc.closed) return Promise.reject(DE('InvalidStateError', 'The peer connection is closed.'));
    var p = pc.chainP.then(function () {
        if (pc.closed) throw DE('InvalidStateError', 'The peer connection is closed.');
        return fn();
    });
    pc.chainP = p.then(function () { }, function () { });
    pc.chainLen++;
    p.then(function () { pc.chainLen--; checkNegotiation(pc); }, function () { pc.chainLen--; checkNegotiation(pc); });
    return p;
}
function setSignaling(pc, st) {
    if (pc.signalingState === st) return;
    pc.signalingState = st;
    fire(pc.self, 'signalingstatechange');
}
function setIce(pc, st) {
    if (pc.iceConnectionState === st) return;
    pc.iceConnectionState = st;
    setTransportState(pc.t.ice, st === 'checking' ? 'checking' : st === 'completed' ? 'completed' : st);
    fire(pc.self, 'iceconnectionstatechange');
}
function setConn(pc, st) {
    if (pc.connectionState === st) return;
    pc.connectionState = st;
    fire(pc.self, 'connectionstatechange');
}
function setGathering(pc, st) {
    if (pc.iceGatheringState === st) return;
    pc.iceGatheringState = st;
    slots(pc.t.ice).gatheringState = st;
    fire(pc.t.ice, 'gatheringstatechange');
    fire(pc.self, 'icegatheringstatechange');
}

/* ---- negotiation needed (JSEP: what the descriptions don't say yet) ---- */
function negotiationNeeded(pc) {
    if (pc.closed || pc.signalingState !== 'stable') return false;
    if (pc.iceRestart) return true;
    var local = pc.currentLocal ? parseSdp(slots(pc.currentLocal).sdp) : null;
    if (pc.channels.length && pc.dataMid === null) return true;
    for (var i = 0; i < pc.transceivers.length; i++) {
        var ts = slots(pc.transceivers[i]);
        if (ts.stopping && !ts.stopped) return true;
        if (ts.stopped) continue;
        if (ts.mid === null) return true;
        if (!local) return true;
        var m = local.media.filter(function (x) { return x.mid === ts.mid; })[0];
        if (!m) return true;
        var want = ts.direction, ss = slots(ts.sender);
        if (/send/.test(want)) {
            var tid = ss.track ? slots(ss.track).id : null;
            var msidOk = !ss.track || m.msids.length === Math.max(1, ss.streams.length);
            if (!msidOk) return true;
        }
        if (pc.lastLocalType === 'offer' ? m.direction !== want : answerDir(ts.remoteOfferDir || 'sendrecv', want) !== m.direction) return true;
    }
    return false;
}
/* (force: a description set that leaves the connection stable, WebRTC 4.4.1.6 2.2.10: the event again if the flag was set
 * before and still is) */
function updateNegotiationNeeded(pc, force) {
    task(function () { checkNegotiation(pc, force); });
}
function checkNegotiation(pc, force) {
    if (pc.closed || pc.chainLen > 0) return;
    if (pc.signalingState !== 'stable') return;
    var need = negotiationNeeded(pc);
    if (!need) { pc.negNeeded = false; return; }
    if (pc.negNeeded && !force) return;
    pc.negNeeded = true;
    task(function () {
        if (pc.closed || !pc.negNeeded || pc.signalingState !== 'stable' || pc.chainLen > 0) return;
        if (!negotiationNeeded(pc)) { pc.negNeeded = false; return; }
        fire(pc.self, 'negotiationneeded');
    });
}

/* ---- ICE gathering and the simulated connection ---- */
function startGathering(pc) {
    if (pc.gathered || pc.closed) return;
    pc.gathered = true;
    var policy = pc.config.iceTransportPolicy;
    task(function () {
        if (pc.closed) return;
        var desc = pc.pendingLocal || pc.currentLocal;
        var parsed = desc ? parseSdp(slots(desc).sdp) : null;
        var mids = parsed ? parsed.media.filter(function (m) { return m.port !== 0; }).map(function (m) { return m.mid; }) : [];
        /* (no transports: nothing to gather, the state as it was) */
        if (!mids.length) { pc.gathered = false; return; }
        setGathering(pc, 'gathering');
        if (policy !== 'relay' && mids.length) {
            pc.port = pc.port || 40000 + Math.floor(Math.random() * 20000);
            var str = 'candidate:' + pc.foundation + ' 1 udp 2122260223 127.0.0.1 ' + pc.port + ' typ host generation 0 ufrag ' + pc.ufrag + ' network-id 1';
            var c = new global.RTCIceCandidate({ candidate: str, sdpMid: mids[0], sdpMLineIndex: 0, usernameFragment: pc.ufrag });
            pc.localCandidates.push({ c: c, str: str, mid: mids[0] });
            slots(pc.t.ice).local = c;
            fire(pc.self, 'icecandidate', global.RTCPeerConnectionIceEvent, { candidate: c, url: null });
        }
        task(function () {
            if (pc.closed) return;
            setGathering(pc, 'complete');
            fire(pc.self, 'icecandidate', global.RTCPeerConnectionIceEvent, { candidate: null });
        });
    });
}
var BAD_PORTS = [0, 1, 7, 9, 11, 13, 15, 17, 19, 20, 21, 22, 23, 25, 37, 42, 43, 53, 69, 77, 79, 87, 95, 101, 102, 103, 104, 109, 110, 111, 113, 115, 117,
    119, 123, 135, 137, 139, 143, 161, 179, 389, 427, 465, 512, 513, 514, 515, 526, 530, 531, 532, 540, 548, 554, 556, 563, 587, 601, 636, 989, 990,
    993, 995, 1719, 1720, 1723, 2049, 3659, 4045, 4190, 5060, 5061, 6000, 6566, 6665, 6666, 6667, 6668, 6669, 6679, 6697, 10080];
function tryConnect(pc) {
    if (pc.closed || !pc.currentLocal || !pc.currentRemote || pc.connected) return;
    var peer = findPeer(pc.remoteUfrag);
    if (!peer || peer === pc || peer.remoteUfrag !== pc.ufrag || !peer.currentLocal || !peer.currentRemote) {
        /* (no peer in this heap: with candidates to try, checking, as if packets went nowhere, then failed; without, new.
         * A TCP candidate at a port Fetch blocks is none to try) */
        var usable = pc.remoteCandStrs.filter(function (c) {
            var p = parseCandidate(String(c.str).replace(/^a=/, ''));
            return p.port !== null && !(p.protocol === 'tcp' && BAD_PORTS.indexOf(p.port) >= 0);
        });
        if (!usable.length || pc.iceConnectionState !== 'new' || pc.checking) return;
        pc.checking = true;
        task(function () {
            if (pc.connected || pc.closed) return;
            setIce(pc, 'checking'); setConn(pc, 'connecting');
            global.setTimeout(function () {
                if (pc.connected || pc.closed || pc.iceConnectionState !== 'checking') return;
                setIce(pc, 'failed'); setConn(pc, 'failed');
            }, 300);
        });
        return;
    }
    [pc, peer].forEach(function (p) { p.connected = true; });
    pc.peer = peer; peer.peer = pc;
    task(function () {
        [pc, peer].forEach(function (p) {
            if (p.closed) return;
            setIce(p, 'checking');
            setConn(p, 'connecting');
            setTransportState(p.t.dtls, 'connecting');
        });
        task(function () {
            [pc, peer].forEach(function (p) {
                if (p.closed) return;
                var other = p === pc ? peer : pc;
                slots(p.t.ice).remote = slots(other.t.ice).local || null;
                slots(p.t.ice).state = 'connected';
                setIce(p, 'connected');
                setTransportState(p.t.dtls, 'connected');
                setConn(p, 'connected');
                if (p.sctp) { setTransportState(p.sctp, 'connected'); }
                p.transceivers.forEach(function (t) {
                    var ts = slots(t);
                    if (ts.currentDirection && /recv/.test(ts.currentDirection)) {
                        var tk = slots(slots(ts.receiver).track);
                        if (tk.muted) { tk.muted = false; fire(slots(ts.receiver).track, 'unmute'); }
                    }
                });
            });
            sctpUp(pc); sctpUp(peer);
        });
    });
}

/* ---- descriptions ---- */
function descObj(type, sdp) { return new global.RTCSessionDescription({ type: type, sdp: sdp }); }
/* (a description attribute: the same object while what it says is the same) */
function memoDesc(pc, d, f) {
    if (!d) return null;
    var k = f === withCandidates0 ? 'memoL' : 'memoR', c = pc[k] || (pc[k] = new WeakMap()), r = f(pc, d), e = c.get(d);
    if (e && slots(e.o).sdp === slots(r).sdp && slots(e.o).type === slots(r).type) return e.o;
    c.set(d, { o: r });
    return r;
}
function withCandidates(pc, d) { return memoDesc(pc, d, withCandidates0); }
function withCandidates0(pc, d) {
    if (!d) return null;
    var ds = slots(d);
    if (!pc.localCandidates.length && pc.iceGatheringState !== 'complete') return descObj(ds.type, ds.sdp);
    var parts = ds.sdp.split(/(?=\r\nm=)/), out = parts[0];
    for (var i = 1; i < parts.length; i++) {
        var sec = parts[i], midm = /a=mid:(\S+)/.exec(sec), mid = midm ? midm[1] : null;
        var add = pc.localCandidates.filter(function (c) { return c.mid === mid; }).map(function (c) { return '\r\na=' + c.str; }).join('');
        if (pc.iceGatheringState === 'complete' && mid === (pc.localCandidates[0] && pc.localCandidates[0].mid)) add += '\r\na=end-of-candidates';
        out += sec.replace(/\r\n$/, '') + add;
    }
    if (!/\r\n$/.test(out)) out += '\r\n';
    return descObj(ds.type, out);
}
function remoteWithCandidates(pc, d) { return memoDesc(pc, d, remoteWithCandidates0); }
function remoteWithCandidates0(pc, d) {
    if (!d) return null;
    var ds = slots(d);
    if (!pc.remoteCandStrs.length) return descObj(ds.type, ds.sdp);
    var parts = ds.sdp.split(/(?=\r\nm=)/), out = parts[0];
    for (var i = 1; i < parts.length; i++) {
        var sec = parts[i], midm = /a=mid:(\S+)/.exec(sec), mid = midm ? midm[1] : null;
        var add = pc.remoteCandStrs.filter(function (c) { return c.mid === mid && sec.indexOf(c.str) < 0; }).map(function (c) { return '\r\na=' + c.str; }).join('');
        out += sec.replace(/\r\n$/, '') + add;
    }
    if (!/\r\n$/.test(out)) out += '\r\n';
    return descObj(ds.type, out);
}
/* (rollback: the transceivers' mids and transports as they were before the offer being rolled back was set) */
function snapOffer(pc) {
    pc.preOffer = { order: pc.mlineOrder.slice(), dataMid: pc.dataMid, dataMline: pc.dataMline,
                    tr: pc.transceivers.map(function (t) { var ts = slots(t); return { t: t, mid: ts.mid, pendingMid: ts.pendingMid, st: slots(ts.sender).transport, rt: slots(ts.receiver).transport }; }) };
}
function restoreOffer(pc) {
    var p = pc.preOffer;
    if (!p) return;
    pc.preOffer = null;
    pc.mlineOrder = p.order;
    pc.dataMid = p.dataMid; pc.dataMline = p.dataMline;
    pc.transceivers.forEach(function (t) {
        var ts = slots(t), was = p.tr.filter(function (x) { return x.t === t; })[0];
        if (was) { ts.mid = was.mid; ts.pendingMid = was.pendingMid; slots(ts.sender).transport = was.st; slots(ts.receiver).transport = was.rt; }
        else if (!ts.everNegotiated) { ts.mid = null; ts.pendingMid = null; slots(ts.sender).transport = null; slots(ts.receiver).transport = null; }
    });
}
function applyMids(pc) {
    pc.transceivers.forEach(function (t) { var ts = slots(t); if (ts.pendingMid && ts.mid === null) ts.mid = ts.pendingMid; if (pc.mlineOrder.indexOf(t) < 0 && ts.mid !== null) pc.mlineOrder.push(t); });
    if (pc.pendingDataMid && pc.dataMid === null) { pc.dataMid = pc.pendingDataMid; pc.dataMline = pc.mlineOrder.length; }
}
function ensureSctp(pc) {
    if (pc.sctp) return;
    pc.sctp = R.create('RTCSctpTransport', { transport: pc.t.dtls, state: 'connecting', maxMessageSize: 262144, maxChannels: null, pc: pc });
    pc.sctpMax = 262144;
}
function transportsFor(pc) {
    pc.transceivers.forEach(function (t) {
        var ts = slots(t);
        if (ts.mid === null || ts.stopped) return;
        slots(ts.sender).transport = pc.t.dtls;
        slots(ts.receiver).transport = pc.t.dtls;
        ts.negotiatedCodecs = codecsFor(ts).map(function (c) { var o = { payloadType: c.payloadType, mimeType: c.mimeType, clockRate: c.clockRate }; if (c.channels) o.channels = c.channels; if (c.sdpFmtpLine) o.sdpFmtpLine = c.sdpFmtpLine; return o; });
    });
}
/* (the remote offer's or answer's media: transceivers matched or made, tracks given) */
function applyRemote(pc, parsed, type) {
    var events = [];
    parsed.media.forEach(function (m, idx) {
        if (m.kind === 'application') {
            ensureSctp(pc);
            if (pc.dataMid === null) { pc.dataMid = m.mid; pc.dataMline = idx; }
            return;
        }
        if (m.kind !== 'audio' && m.kind !== 'video') return;
        var t = pc.transceivers.filter(function (x) { var ts = slots(x); return ts.mid === m.mid || ts.pendingMid === m.mid; })[0];
        if (!t && type === 'offer') {
            /* (one addTrack made, of the kind, not yet in a description) */
            t = pc.transceivers.filter(function (x) { var ts = slots(x); return ts.kind === m.kind && ts.mid === null && !ts.pendingMid && !ts.stopped && ts.fromAddTrack; })[0];
            if (!t) { t = newTransceiver(pc, m.kind, null, { direction: 'recvonly' }); }
            slots(t).pendingMid = m.mid;
            slots(t).mid = m.mid;
            if (pc.mlineOrder.indexOf(t) < 0) pc.mlineOrder.push(t);
        }
        if (!t) return;
        var ts = slots(t);
        if (m.port === 0) { if (!ts.stopped) { ts.stopped = true; ts.stopping = false; ts.currentDirection = null; } return; }
        ts.mid = m.mid;
        var remoteSends = /send/.test(m.direction);
        var rs = slots(ts.receiver);
        /* (the streams the remote side gave the track) */
        var streams = [];
        m.msids.forEach(function (x) {
            if (x.stream === '-') return;
            pc.remoteStreams[x.stream] = pc.remoteStreams[x.stream] || makeStream([], x.stream);
            var st = pc.remoteStreams[x.stream];
            if (slots(st).tracks.indexOf(rs.track) < 0) slots(st).tracks.push(rs.track);
            streams.push(st);
        });
        var wasRecv = ts.firedTrack;
        if (remoteSends && !wasRecv && /recv/.test(type === 'answer' ? ts.direction : answerDir(m.direction, ts.direction) === 'inactive' ? 'inactive' : 'recv')) {
            ts.firedTrack = true;
            events.push({ receiver: ts.receiver, track: rs.track, streams: streams, transceiver: t });
        }
        if (!remoteSends && ts.firedTrack) { ts.firedTrack = false; }
        if (type === 'answer') {
            ts.currentDirection = invertDir(m.direction);
            if (!/recv/.test(ts.currentDirection) && !slots(rs.track).muted) { slots(rs.track).muted = true; }
        } else ts.remoteOfferDir = m.direction;
    });
    return events;
}
function invertDir(d) { return d === 'sendonly' ? 'recvonly' : d === 'recvonly' ? 'sendonly' : d; }
function fireTracks(pc, events) {
    events.forEach(function (e) { fire(pc.self, 'track', global.RTCTrackEvent, e); });
}

/* ---- configuration ---- */
var ICE_POLICIES = ['all', 'relay'], BUNDLE = ['balanced', 'max-compat', 'max-bundle'], MUX = ['require', 'negotiate'];
function readConfig(o, old) {
    var c = { iceServers: [], iceTransportPolicy: 'all', bundlePolicy: 'balanced', rtcpMuxPolicy: 'require', iceCandidatePoolSize: 0, certificates: [] };
    if (o === undefined || o === null) o = {};
    if (!isObj(o)) throw TE('The configuration is not an object.');
    if (o.iceTransportPolicy !== undefined) { var p = String(o.iceTransportPolicy); if (ICE_POLICIES.indexOf(p) < 0) throw TE("The provided value '" + p + "' is not a valid enum value of type RTCIceTransportPolicy."); c.iceTransportPolicy = p; }
    if (o.bundlePolicy !== undefined) { var b = String(o.bundlePolicy); if (BUNDLE.indexOf(b) < 0) throw TE("The provided value '" + b + "' is not a valid enum value of type RTCBundlePolicy."); c.bundlePolicy = b; }
    if (o.rtcpMuxPolicy !== undefined) { var x = String(o.rtcpMuxPolicy); if (MUX.indexOf(x) < 0) throw TE("The provided value '" + x + "' is not a valid enum value of type RTCRtcpMuxPolicy."); c.rtcpMuxPolicy = x; }
    if (o.iceCandidatePoolSize !== undefined) {
        var n = Number(o.iceCandidatePoolSize);
        if (!isFinite(n) || n < 0 || n > 255) throw TE('iceCandidatePoolSize is outside [0, 255].');
        c.iceCandidatePoolSize = Math.trunc(n);
    }
    if (o.peerIdentity !== undefined) c.peerIdentity = String(o.peerIdentity);
    if (o.certificates !== undefined) {
        if (!isObj(o.certificates) || typeof o.certificates[Symbol.iterator] !== 'function') throw TE('certificates is not a sequence.');
        c.certificates = Array.from(o.certificates).map(function (ce) {
            var cs = slots(ce);
            if (!cs || cs.fingerprint === undefined) throw TE('A certificate is not an RTCCertificate.');
            if (cs.expires <= Date.now()) throw DE('InvalidAccessError', 'A certificate has expired.');
            return ce;
        });
    }
    if (o.iceServers !== undefined) {
        if (!isObj(o.iceServers) || typeof o.iceServers[Symbol.iterator] !== 'function') throw TE('iceServers is not a sequence.');
        c.iceServers = Array.from(o.iceServers).map(function (srv) {
            if (!isObj(srv)) throw TE('An ice server is not an object.');
            if (srv.urls === undefined) throw TE("Failed to read the 'urls' property from 'RTCIceServer': Required member is undefined.");
            var urls = typeof srv.urls === 'string' ? [srv.urls] : Array.from(srv.urls).map(String);
            if (!urls.length) throw DE('SyntaxError', 'The ice server has no URLs.');
            urls.forEach(function (u) {
                var m = /^(stun|stuns|turn|turns):([^?]*)(\?transport=(udp|tcp))?$/i.exec(u);
                if (!m) { if (/^[a-z]+:/i.test(u) && !/^(stun|stuns|turn|turns):/i.test(u)) throw DE('SyntaxError', "The URL '" + u + "' isn't a STUN or TURN URL."); throw DE('SyntaxError', "The URL '" + u + "' is invalid."); }
                var scheme = m[1].toLowerCase();
                if (!m[2] || /[\s#]/.test(m[2])) throw DE('SyntaxError', "The URL '" + u + "' is invalid.");
                /* (host[:port]: an IPv6 address in brackets, no userinfo, no path, a port of 16 bits) */
                var hp = m[2], hm = hp[0] === '[' ? /^\[[0-9a-f:.]+\](?::(\d+))?$/i.exec(hp) : /^([^:\/\[\]@]+)(?::(\d+))?$/.exec(hp);
                var port = hm ? (hp[0] === '[' ? hm[1] : hm[2]) : undefined;
                if (!hm || (port !== undefined && (port === '' || Number(port) > 65535))) throw DE('SyntaxError', "The URL '" + u + "' is invalid.");
                if ((scheme === 'stun' || scheme === 'stuns') && m[3]) throw DE('SyntaxError', "A STUN URL can't have a transport.");
            });
            urls.forEach(function (u) {
                if (/^turns?:/i.test(u) && (srv.username === undefined || srv.credential === undefined || srv.credential === ''))
                    throw DE('InvalidAccessError', 'A TURN server needs a username and a credential.');
            });
            var out = { urls: urls };
            if (srv.username !== undefined) out.username = String(srv.username);
            if (srv.credential !== undefined) out.credential = String(srv.credential);
            return out;
        });
    }
    if (old) {
        if (c.bundlePolicy !== old.bundlePolicy) throw DE('InvalidModificationError', 'bundlePolicy cannot be changed.');
        if (c.rtcpMuxPolicy !== old.rtcpMuxPolicy) throw DE('InvalidModificationError', 'rtcpMuxPolicy cannot be changed.');
        if (o.certificates !== undefined && (c.certificates.length !== old.certificates.length || c.certificates.some(function (x, i) { return x !== old.certificates[i]; })))
            throw DE('InvalidModificationError', 'certificates cannot be changed.');
        if (o.certificates === undefined) c.certificates = old.certificates;
        if (c.iceCandidatePoolSize !== old.iceCandidatePoolSize && old.localSet) throw DE('InvalidModificationError', 'iceCandidatePoolSize cannot be changed once a local description is set.');
    }
    return c;
}

/* ================================================================ RTCPeerConnection */
function pcOf(self, what) { var s = slots(self); if (!s || !s.isPC) throw TE('Illegal invocation'); return s; }
function legacy(a, n) { return typeof a[0] === 'function'; }
function legacyWrap(p, ok, bad) {
    return p.then(function (v) { if (typeof ok === 'function') ok(v); }, function (e) { if (typeof bad === 'function') bad(e); });
}
impl.RTCPeerConnection = {
    construct: function (self, a, s) {
        var cfg = readConfig(a[0], null);
        s.isPC = true; s.self = self; s.config = cfg;
        s.signalingState = 'stable'; s.iceGatheringState = 'new'; s.iceConnectionState = 'new'; s.connectionState = 'new';
        s.pendingLocal = s.currentLocal = s.pendingRemote = s.currentRemote = null;
        s.transceivers = []; s.mlineOrder = []; s.channels = []; s.sctp = null; s.dataMid = null; s.dataMline = null; s.pendingDataMid = null;
        s.chainP = Promise.resolve(); s.chainLen = 0;
        s.ufrag = rnd(4, 'abcdefghijklmnopqrstuvwxyz0123456789'); s.pwd = rnd(24);
        s.fingerprint = cfg.certificates.length ? slots(cfg.certificates[0]).fingerprint : slots(newCertificate(2592000000)).fingerprint;
        s.cname = rnd(16); s.sessionId = String(Math.floor(Math.random() * 1e15)); s.sdpVersion = 1; s.foundation = String(Math.floor(Math.random() * 4e9));
        s.t = newTransports(s);
        s.localCandidates = []; s.remoteCandidates = []; s.remoteCandStrs = []; s.remoteStreams = {};
        s.canTrickle = null;
        PCS.push(s);
    },
    get_localDescription: function (self, s) { return withCandidates(s, s.pendingLocal || s.currentLocal); },
    get_currentLocalDescription: function (self, s) { return withCandidates(s, s.currentLocal); },
    get_pendingLocalDescription: function (self, s) { return withCandidates(s, s.pendingLocal); },
    get_remoteDescription: function (self, s) { return remoteWithCandidates(s, s.pendingRemote || s.currentRemote); },
    get_currentRemoteDescription: function (self, s) { return remoteWithCandidates(s, s.currentRemote); },
    get_pendingRemoteDescription: function (self, s) { return remoteWithCandidates(s, s.pendingRemote); },
    get_signalingState: function (self, s) { return s.signalingState; },
    get_iceGatheringState: function (self, s) { return s.iceGatheringState; },
    get_iceConnectionState: function (self, s) { return s.iceConnectionState; },
    get_connectionState: function (self, s) { return s.connectionState; },
    get_canTrickleIceCandidates: function (self, s) { return s.canTrickle; },
    get_sctp: function (self, s) { return s.sctp && (s.currentRemote || s.pendingRemote) ? s.sctp : null; },
    get_peerIdentity: function (self, s) { return s.peerIdentityP || (s.peerIdentityP = new Promise(function () { })); },
    get_idpLoginUrl: function () { return null; },
    static_generateCertificate: function (a) { return generateCertificate(a[0]); },
    getConfiguration: function (self, a, s) {
        var c = s.config;
        return { iceServers: c.iceServers.map(function (x) { return Object.assign({}, x); }), iceTransportPolicy: c.iceTransportPolicy, bundlePolicy: c.bundlePolicy,
                 rtcpMuxPolicy: c.rtcpMuxPolicy, iceCandidatePoolSize: c.iceCandidatePoolSize, certificates: c.certificates.slice() };
    },
    setConfiguration: function (self, a, s) {
        if (s.closed) throw DE('InvalidStateError', 'The peer connection is closed.');
        var old = Object.assign({}, s.config, { localSet: !!(s.currentLocal || s.pendingLocal) });
        s.config = readConfig(a[0], old);
    },
    createOffer: function (self, a, s) {
        if (legacy(a)) return legacyWrap(impl.RTCPeerConnection.createOffer(self, [a[2]], s), a[0], a[1]);
        var o = a[0] || {};
        return chain(s, function () {
            if (o.offerToReceiveAudio !== undefined || o.offerToReceiveVideo !== undefined) legacyOfferToReceive(s, o);
            if (s.signalingState !== 'stable' && s.signalingState !== 'have-local-offer') throw DE('InvalidStateError', 'createOffer needs a stable or have-local-offer state.');
            if (o.iceRestart) s.iceRestart = true;
            if (s.iceRestart) { s.ufrag = rnd(4, 'abcdefghijklmnopqrstuvwxyz0123456789'); s.pwd = rnd(24); s.iceRestart = false; }
            var sdp = buildSdp(s, 'offer', null);
            s.lastOffer = sdp;
            return descObj('offer', sdp).toJSON ? { type: 'offer', sdp: sdp } : null;
        });
    },
    createAnswer: function (self, a, s) {
        if (legacy(a)) return legacyWrap(impl.RTCPeerConnection.createAnswer(self, [], s), a[0], a[1]);
        return chain(s, function () {
            if (s.signalingState !== 'have-remote-offer' && s.signalingState !== 'have-local-pranswer') throw DE('InvalidStateError', 'createAnswer needs a remote offer.');
            var sdp = buildSdp(s, 'answer', s.remoteParsed);
            s.lastAnswer = sdp;
            return { type: 'answer', sdp: sdp };
        });
    },
    setLocalDescription: function (self, a, s) {
        if (legacy(a)) return legacyWrap(impl.RTCPeerConnection.setLocalDescription(self, [], s), a[0], a[1]);
        var d = a[0];
        return chain(s, function () {
            var type = d && d.type !== undefined ? String(d.type) : null, sdp = d && d.sdp !== undefined && d.sdp !== null ? String(d.sdp) : '';
            if (type === null) type = s.signalingState === 'have-remote-offer' || s.signalingState === 'have-local-pranswer' ? 'answer' : 'offer';
            if (SDP_TYPES.indexOf(type) < 0) throw TE("The provided value '" + type + "' is not a valid enum value of type RTCSdpType.");
            if (type === 'rollback') {
                if (s.signalingState !== 'have-local-offer' && s.signalingState !== 'have-local-pranswer') throw DE('InvalidStateError', 'Nothing to roll back.');
                s.pendingLocal = null;
                if (s.preOffer) restoreOffer(s);
                else s.transceivers.forEach(function (t) { var ts = slots(t); if (ts.mid === null || !s.mlineOrder.length || s.mlineOrder.indexOf(t) < 0) ts.pendingMid = ts.mid; });
                setSignaling(s, 'stable');
                updateNegotiationNeeded(s);
                return undefined;
            }
            if (type === 'offer') {
                if (s.signalingState !== 'stable' && s.signalingState !== 'have-local-offer') throw DE('InvalidStateError', "An offer can't be set in state " + s.signalingState + '.');
                if (!sdp) { sdp = buildSdp(s, 'offer', null); s.lastOffer = sdp; }
                else if (sdp !== s.lastOffer) throw DE('InvalidModificationError', "The offer isn't the last one createOffer made.");
                if (s.signalingState === 'stable') snapOffer(s);
                s.pendingLocal = descObj('offer', sdp);
                s.lastLocalType = 'offer';
                applyMids(s);
                /* (the transports the offer's sections will use, and the offerer's ICE role) */
                s.transceivers.forEach(function (t) { var ts = slots(t); if (ts.mid === null || ts.stopped) return; if (!slots(ts.sender).transport) slots(ts.sender).transport = s.t.dtls; if (!slots(ts.receiver).transport) slots(ts.receiver).transport = s.t.dtls; });
                if (slots(s.t.ice).role === 'unknown') slots(s.t.ice).role = 'controlling';
                if (s.channels.length || s.dataMid !== null) ensureSctp(s);
                setSignaling(s, 'have-local-offer');
            } else {
                if (s.signalingState !== 'have-remote-offer' && s.signalingState !== 'have-local-pranswer') throw DE('InvalidStateError', "An answer can't be set in state " + s.signalingState + '.');
                if (!sdp) { sdp = buildSdp(s, 'answer', s.remoteParsed); s.lastAnswer = sdp; }
                else if (sdp !== s.lastAnswer) throw DE('InvalidModificationError', "The answer isn't the last one createAnswer made.");
                var parsed = parseSdp(sdp);
                s.lastLocalType = 'answer';
                if (type === 'pranswer') { s.pendingLocal = descObj('pranswer', sdp); setSignaling(s, 'have-local-pranswer'); }
                else {
                    s.currentLocal = descObj('answer', sdp); s.pendingLocal = null;
                    s.currentRemote = s.pendingRemote; s.pendingRemote = null;
                    s.dtlsRole = 'client';
                    if (parsed) parsed.media.forEach(function (m) {
                        var t = s.transceivers.filter(function (x) { return slots(x).mid === m.mid; })[0];
                        if (t) { var ts = slots(t); ts.currentDirection = m.port === 0 ? null : m.direction; if (ts.stopping) { ts.stopped = true; ts.stopping = false; ts.currentDirection = null; } }
                    });
                    setSignaling(s, 'stable');
                    transportsFor(s);
                }
            }
            startGathering(s);
            if (s.signalingState === 'stable') { tryConnect(s); updateNegotiationNeeded(s, true); }
            return undefined;
        });
    },
    setRemoteDescription: function (self, a, s) {
        if (legacy(a)) return legacyWrap(impl.RTCPeerConnection.setRemoteDescription(self, [], s), a[1], a[2]);
        var d = a[0];
        if (!isObj(d)) return Promise.reject(TE("Failed to execute 'setRemoteDescription': The description is not an object."));
        if (d.type === undefined) return Promise.reject(TE("Failed to execute 'setRemoteDescription': required member type is undefined."));
        var type = String(d.type);
        if (SDP_TYPES.indexOf(type) < 0) return Promise.reject(TE("The provided value '" + type + "' is not a valid enum value of type RTCSdpType."));
        var sdp = d.sdp === undefined || d.sdp === null ? '' : String(d.sdp);
        return chain(s, function () {
            if (type === 'rollback') {
                if (s.signalingState !== 'have-remote-offer' && s.signalingState !== 'have-remote-pranswer') throw DE('InvalidStateError', 'Nothing to roll back.');
                s.pendingRemote = null; s.remoteParsed = s.currentRemote ? parseSdp(slots(s.currentRemote).sdp) : null;
                /* (a transceiver the offer made goes, unless addTrack has used it since; the others get their state back) */
                s.transceivers = s.transceivers.filter(function (t) { var ts = slots(t); if (ts.createdByRemote && !ts.everNegotiated && !ts.addTrackUsed) { s.mlineOrder = s.mlineOrder.filter(function (x) { return x !== t; }); return false; } return true; });
                restoreOffer(s);
                setSignaling(s, 'stable');
                updateNegotiationNeeded(s);
                return undefined;
            }
            var parsed = parseSdp(sdp);
            if (!parsed) throw new global.RTCError({ errorDetail: 'sdp-syntax-error', sdpLineNumber: 1 }, 'The SDP does not parse.');
            if (type === 'offer') {
                if (s.signalingState !== 'stable' && s.signalingState !== 'have-remote-offer') {
                    if (s.signalingState === 'have-local-offer') {
                        /* (glare: an implicit rollback first) */
                        s.pendingLocal = null;
                        setSignaling(s, 'stable');
                    } else throw DE('InvalidStateError', "An offer can't be set in state " + s.signalingState + '.');
                }
            } else if (s.signalingState !== 'have-local-offer' && s.signalingState !== 'have-remote-pranswer') throw DE('InvalidStateError', "An answer can't be set in state " + s.signalingState + '.');
            s.remoteParsed = parsed;
            if (type === 'offer' && slots(s.t.ice).role === 'unknown') slots(s.t.ice).role = 'controlled';
            if (parsed.ufrag && s.remoteUfrag && parsed.ufrag !== s.remoteUfrag) {
                s.connected = false; s.remoteCandidates = []; s.remoteCandStrs = [];
                /* (a remote ICE restart: an answer to it with fresh credentials of our own) */
                if (type === 'offer' && s.currentLocal) { s.ufrag = rnd(4, 'abcdefghijklmnopqrstuvwxyz0123456789'); s.pwd = rnd(24); }
            }
            s.remoteUfrag = parsed.ufrag; s.remotePwd = parsed.pwd;
            s.canTrickle = parsed.trickle;
            parsed.media.forEach(function (m) { m.candidates.forEach(function (c) { s.remoteCandStrs.push({ mid: m.mid, str: c }); }); });
            if (type === 'offer' && s.signalingState === 'stable') snapOffer(s);
            var before = s.transceivers.length;
            var events = applyRemote(s, parsed, type);
            s.transceivers.slice(before).forEach(function (t) { slots(t).createdByRemote = true; });
            if (type === 'offer') {
                s.pendingRemote = descObj('offer', sdp);
                setSignaling(s, 'have-remote-offer');
            } else if (type === 'pranswer') {
                s.pendingRemote = descObj('pranswer', sdp);
                setSignaling(s, 'have-remote-pranswer');
            } else {
                s.currentRemote = descObj('answer', sdp); s.pendingRemote = null;
                s.currentLocal = s.pendingLocal; s.pendingLocal = null;
                s.dtlsRole = parsed.setup === 'active' ? 'server' : 'client';
                s.transceivers.forEach(function (t) { var ts = slots(t); ts.everNegotiated = true; if (ts.stopping) { ts.stopped = true; ts.stopping = false; ts.currentDirection = null; } });
                setSignaling(s, 'stable');
                transportsFor(s);
            }
            fireTracks(s, events);
            if (s.signalingState === 'stable') { tryConnect(s); updateNegotiationNeeded(s, true); }
            return undefined;
        });
    },
    addIceCandidate: function (self, a, s) {
        /* (a line into the remote description's m-section (all of them: -1), RTCPeerConnection "add ICE candidate") */
        var sdpAdd = function (rd, which, line) {
            /* (as remote candidates are: the description read back gets the line in that section, remoteWithCandidates) */
            var med = parseSdp(slots(rd).sdp).media;
            med.forEach(function (m, i) {
                if (which >= 0 && i !== which) return;
                var str = line.replace(/^a=/, '');
                if (!s.remoteCandStrs.some(function (c) { return c.mid === m.mid && c.str === str; })) s.remoteCandStrs.push({ mid: m.mid, str: str });
            });
        };
        if (legacy(a)) return legacyWrap(impl.RTCPeerConnection.addIceCandidate(self, [a[0]], s), a[1], a[2]);
        var c = a[0];
        if (typeof a[0] === 'function') c = undefined;
        return chain(s, function () {
            if (c === undefined || c === null || (isObj(c) && (c.candidate === '' || c.candidate === undefined) && !slots(c) && c.sdpMid == null && c.sdpMLineIndex == null)) {
                if (!s.pendingRemote && !s.currentRemote) throw DE('InvalidStateError', 'There is no remote description.');
                sdpAdd(s.pendingRemote || s.currentRemote, -1, 'a=end-of-candidates');
                return undefined;
            }
            var cs = slots(c), cand, mid, idx, uf;
            if (cs && cs.candidate !== undefined) { cand = cs.candidate; mid = cs.sdpMid; idx = cs.sdpMLineIndex; uf = cs.usernameFragment; }
            else { cand = c.candidate === undefined ? '' : String(c.candidate); mid = c.sdpMid === undefined ? null : c.sdpMid; idx = c.sdpMLineIndex === undefined ? null : c.sdpMLineIndex; uf = c.usernameFragment === undefined ? null : c.usernameFragment; }
            if (mid === null && idx === null) throw TE('sdpMid and sdpMLineIndex are both null.');
            var rd = s.pendingRemote || s.currentRemote;
            if (!rd) throw DE('InvalidStateError', 'There is no remote description.');
            var parsed = parseSdp(slots(rd).sdp);
            var media = parsed.media;
            var m = mid !== null ? media.filter(function (x) { return x.mid === String(mid); })[0] : media[idx];
            if (!m) throw DE('OperationError', 'The candidate names no media section of the remote description.');
            if (uf !== null && uf !== undefined && String(uf) !== (m.ufrag || parsed.ufrag)) throw DE('OperationError', 'The candidate is for another ICE generation.');
            if (cand === '') { sdpAdd(rd, media.indexOf(m), 'a=end-of-candidates'); return undefined; }
            /* (an SDP attribute line's form too, a=candidate:...) */
            var p = parseCandidate(cand.replace(/^a=/, ''));
            if (!p.foundation || p.port === null || !p.type) throw DE('OperationError', 'The candidate does not parse.');
            var ic = cs && cs.candidate !== undefined ? c : new global.RTCIceCandidate({ candidate: cand, sdpMid: m.mid, sdpMLineIndex: media.indexOf(m), usernameFragment: uf });
            s.remoteCandidates.push(ic);
            var line = cand.replace(/^a=/, '');
            s.remoteCandStrs.push({ mid: m.mid, str: line });
            tryConnect(s);
            return undefined;
        });
    },
    restartIce: function (self, a, s) {
        if (s.closed) return;
        /* (the credentials to replace: those of the local descriptions there are; none yet, nothing to restart) */
        if (s.currentLocal || s.pendingLocal) { s.iceRestart = true; s.negNeeded = false; }
        updateNegotiationNeeded(s);
    },
    close: function (self, a, s) {
        if (s.closed) return;
        s.closed = true;
        s.signalingState = 'closed';
        s.transceivers.forEach(function (t) {
            var ts = slots(t);
            ts.stopped = true; ts.stopping = false; ts.currentDirection = null;
            var tk = slots(slots(ts.receiver).track);
            if (tk.readyState !== 'ended') { tk.readyState = 'ended'; }
        });
        s.channels.forEach(function (c) {
            var cs = slots(c);
            if (cs.readyState === 'closed') return;
            var other = cs.remote ? slots(cs.remote) : null;
            cs.readyState = 'closed';
            if (other && other.readyState !== 'closed') {
                other.readyState = 'closing';
                task(function () { fire(other.self, 'closing'); task(function () { other.readyState = 'closed'; fire(other.self, 'close'); }); });
            }
        });
        s.iceConnectionState = 'closed'; s.connectionState = 'closed';
        slots(s.t.ice).state = 'closed'; slots(s.t.dtls).state = 'closed';
        if (s.sctp) slots(s.sctp).state = 'closed';
        var peer = s.peer;
        if (peer && !peer.closed) task(function () { setIce(peer, 'disconnected'); setConn(peer, 'disconnected'); });
    },
    createDataChannel: function (self, a, s) {
        if (s.closed) throw DE('InvalidStateError', 'The peer connection is closed.');
        var label = String(a[0]), o = a[1] === undefined || a[1] === null ? {} : a[1];
        if (!isObj(o)) throw TE('The data channel options are not an object.');
        var enc = new global.TextEncoder();
        if (enc.encode(label).length > 65535) throw TE('The label is longer than 65535 bytes.');
        var protocol = o.protocol === undefined ? '' : String(o.protocol);
        if (enc.encode(protocol).length > 65535) throw TE('The protocol is longer than 65535 bytes.');
        var us = function (v, what) {
            var n = Number(v);
            if (!isFinite(n)) throw TE(what + ' is not a finite number.');
            n = Math.trunc(n);
            if (n < 0 || n > 65535) throw TE(what + ' is outside [0, 65535].');
            return n;
        };
        var init = { ordered: o.ordered, protocol: protocol, negotiated: !!o.negotiated, priority: o.priority };
        if (o.maxPacketLifeTime !== undefined && o.maxPacketLifeTime !== null) init.maxPacketLifeTime = us(o.maxPacketLifeTime, 'maxPacketLifeTime');
        if (o.maxRetransmits !== undefined && o.maxRetransmits !== null) init.maxRetransmits = us(o.maxRetransmits, 'maxRetransmits');
        if (init.maxPacketLifeTime !== undefined && init.maxRetransmits !== undefined) throw TE('maxPacketLifeTime and maxRetransmits cannot both be set.');
        if (o.id !== undefined && o.id !== null) init.id = us(o.id, 'id');
        if (init.negotiated && init.id === undefined) throw TE('A negotiated data channel needs an id.');
        if (init.id !== undefined && init.id > 65534) throw TE('The id is more than 65534.');
        if (init.priority !== undefined && ['very-low', 'low', 'medium', 'high'].indexOf(String(init.priority)) < 0) throw TE('The priority is invalid.');
        if (init.id !== undefined && s.channels.some(function (c) { var x = slots(c); return x.id === init.id && x.readyState !== 'closed'; })) throw DE('OperationError', 'The id is in use.');
        var first = !s.channels.length && s.dataMid === null;
        var ch = newChannel(s, label, init);
        if (typeof noTransferSoon === 'function') noTransferSoon(ch);
        if (s.connected && s.sctp) { allocId(s, slots(ch)); sctpUp(s); }
        else if (s.dtlsRole) allocId(s, slots(ch));
        if (first) updateNegotiationNeeded(s);
        return ch;
    },
    addTrack: function (self, a, s) {
        var track = a[0];
        if (!slots(track) || slots(track).kind === undefined) throw TE("Failed to execute 'addTrack': parameter 1 is not of type 'MediaStreamTrack'.");
        if (s.closed) throw DE('InvalidStateError', 'The peer connection is closed.');
        var streams = a.slice(1);
        if (s.transceivers.some(function (t) { return slots(slots(t).sender).track === track && !slots(t).stopped; })) throw DE('InvalidAccessError', 'The track already has a sender.');
        var kind = slots(track).kind;
        var reuse = s.transceivers.filter(function (t) {
            var ts = slots(t);
            return ts.kind === kind && !ts.stopped && !ts.stopping && !slots(ts.sender).track && !ts.sentOnce;
        })[0];
        var t;
        if (reuse) {
            t = reuse;
            var rs = slots(t);
            rs.addTrackUsed = true;
            slots(rs.sender).track = track;
            slots(rs.sender).streams = streams;
            rs.direction = rs.direction === 'recvonly' ? 'sendrecv' : rs.direction === 'inactive' ? 'sendonly' : rs.direction;
        } else {
            t = newTransceiver(s, kind, track, { direction: 'sendrecv', streams: streams });
            slots(t).fromAddTrack = true;
        }
        slots(t).sentOnce = true;
        updateNegotiationNeeded(s);
        return slots(t).sender;
    },
    removeTrack: function (self, a, s) {
        var snd = a[0], ss = slots(snd);
        if (!ss || ss.kind === undefined || !ss.pc) throw TE("Failed to execute 'removeTrack': parameter 1 is not of type 'RTCRtpSender'.");
        if (s.closed) throw DE('InvalidStateError', 'The peer connection is closed.');
        if (ss.pc !== s) throw DE('InvalidAccessError', "The sender isn't this connection's.");
        if (!ss.track) return;
        ss.track = null;
        var ts = ss.transceiver;
        if (ts && !ts.stopped) ts.direction = ts.direction === 'sendrecv' ? 'recvonly' : ts.direction === 'sendonly' ? 'inactive' : ts.direction;
        updateNegotiationNeeded(s);
    },
    addTransceiver: function (self, a, s) {
        var x = a[0], o = a[1] === undefined || a[1] === null ? {} : a[1];
        var kind, track = null;
        if (slots(x) && slots(x).kind !== undefined && typeof x !== 'string') { track = x; kind = slots(x).kind; }
        else {
            kind = String(x);
            if (kind !== 'audio' && kind !== 'video') throw TE("The kind '" + kind + "' is not 'audio' or 'video'.");
        }
        if (s.closed) throw DE('InvalidStateError', 'The peer connection is closed.');
        var dir = o.direction === undefined ? 'sendrecv' : String(o.direction);
        if (['sendrecv', 'sendonly', 'recvonly', 'inactive'].indexOf(dir) < 0) throw TE("The provided value '" + dir + "' is not a valid enum value of type RTCRtpTransceiverDirection.");
        var enc = o.sendEncodings !== undefined ? normEncodings(o.sendEncodings, kind) : null;
        var t = newTransceiver(s, kind, track, { direction: dir, streams: o.streams ? Array.from(o.streams) : [], sendEncodings: enc || undefined });
        if (enc) slots(slots(t).sender).encodings = enc;
        if (track) slots(t).sentOnce = true;
        updateNegotiationNeeded(s);
        return t;
    },
    getSenders: function (self, a, s) { return s.transceivers.filter(function (t) { return !slots(t).stopped; }).map(function (t) { return slots(t).sender; }); },
    getReceivers: function (self, a, s) { return s.transceivers.filter(function (t) { return !slots(t).stopped; }).map(function (t) { return slots(t).receiver; }); },
    getTransceivers: function (self, a, s) { return s.transceivers.filter(function (t) { return !slots(t).stopped || !s.closed; }).slice(); },
    getStats: function (self, a, s) {
        var sel = a[0];
        if (sel !== undefined && sel !== null && (!slots(sel) || slots(sel).kind === undefined)) return Promise.reject(TE("Failed to execute 'getStats': parameter 1 is not of type 'MediaStreamTrack'."));
        if (sel && !s.transceivers.some(function (t) { var ts = slots(t); return slots(ts.sender).track === sel || slots(ts.receiver).track === sel; }))
            return Promise.reject(DE('InvalidAccessError', 'The track is not one of this connection.'));
        return new Promise(function (resolve) { task(function () { resolve(statsReport(s, sel)); }); });
    }
};
function legacyOfferToReceive(s, o) {
    [['audio', o.offerToReceiveAudio], ['video', o.offerToReceiveVideo]].forEach(function (p) {
        if (p[1] === undefined) return;
        var want = !!p[1];
        var ts = s.transceivers.filter(function (t) { return slots(t).kind === p[0] && !slots(t).stopped; });
        if (want && !ts.some(function (t) { return /recv/.test(slots(t).direction); })) {
            var existing = ts.filter(function (t) { return slots(t).direction === 'sendonly' || slots(t).direction === 'inactive'; })[0];
            if (existing) slots(existing).direction = slots(existing).direction === 'sendonly' ? 'sendrecv' : 'recvonly';
            else newTransceiver(s, p[0], null, { direction: 'recvonly' });
        } else if (!want) ts.forEach(function (t) { var x = slots(t); x.direction = x.direction === 'sendrecv' ? 'sendonly' : x.direction === 'recvonly' ? 'inactive' : x.direction; });
    });
}

/* ---- stats ---- */
function statsReport(s, sel) {
    var now = global.performance ? global.performance.timeOrigin + global.performance.now() : Date.now();
    var m = new Map();
    var add = function (o) { o.timestamp = now; m.set(o.id, o); };
    add({ id: 'P', type: 'peer-connection', dataChannelsOpened: s.openedChannels || 0, dataChannelsClosed: s.closedChannels || 0 });
    if (s.currentLocal) {
        add({ id: 'T01', type: 'transport', bytesSent: 0, bytesReceived: 0, dtlsState: slots(s.t.dtls).state, selectedCandidatePairId: s.connected ? 'CP01' : undefined,
              localCertificateId: 'CF01', remoteCertificateId: s.connected ? 'CF02' : undefined, iceRole: s.dtlsRole === 'client' ? 'controlled' : 'controlling', iceState: slots(s.t.ice).state, dtlsRole: s.dtlsRole || 'unknown', packetsSent: 0, packetsReceived: 0 });
        add({ id: 'CF01', type: 'certificate', fingerprint: s.fingerprint, fingerprintAlgorithm: 'sha-256', base64Certificate: 'MIIB' });
        if (s.connected) {
            add({ id: 'CF02', type: 'certificate', fingerprint: s.peer ? s.peer.fingerprint : s.fingerprint, fingerprintAlgorithm: 'sha-256', base64Certificate: 'MIIB' });
            add({ id: 'CP01', type: 'candidate-pair', transportId: 'T01', localCandidateId: 'IL01', remoteCandidateId: 'IR01', state: 'succeeded', nominated: true, bytesSent: 0, bytesReceived: 0, totalRoundTripTime: 0, currentRoundTripTime: 0, requestsReceived: 1, requestsSent: 1, responsesReceived: 1, responsesSent: 1, consentRequestsSent: 1, packetsDiscardedOnSend: 0, bytesDiscardedOnSend: 0, lastPacketReceivedTimestamp: now, lastPacketSentTimestamp: now });
            add({ id: 'IL01', type: 'local-candidate', transportId: 'T01', address: '127.0.0.1', port: s.port || 9, protocol: 'udp', candidateType: 'host', priority: 2122260223, usernameFragment: s.ufrag, foundation: s.foundation });
            add({ id: 'IR01', type: 'remote-candidate', transportId: 'T01', address: '127.0.0.1', port: s.peer ? s.peer.port || 9 : 9, protocol: 'udp', candidateType: 'host', priority: 2122260223, usernameFragment: s.remoteUfrag, foundation: s.peer ? s.peer.foundation : '1' });
        }
    }
    s.channels.forEach(function (c, i) {
        var cs = slots(c);
        add({ id: 'D' + i, type: 'data-channel', label: cs.label, protocol: cs.protocol, dataChannelIdentifier: cs.id === null ? undefined : cs.id, state: cs.readyState, messagesSent: 0, bytesSent: 0, messagesReceived: 0, bytesReceived: 0 });
    });
    s.transceivers.forEach(function (t, i) {
        var ts = slots(t), ss = slots(ts.sender), rs = slots(ts.receiver);
        if (ts.mid === null || ts.stopped) return;
        var codecs = ts.negotiatedCodecs || [];
        var cid = codecs.length ? 'CIT01_' + codecs[0].payloadType + '_' + i : undefined;
        if (cid) add({ id: cid, type: 'codec', transportId: 'T01', payloadType: codecs[0].payloadType, mimeType: codecs[0].mimeType, clockRate: codecs[0].clockRate, channels: codecs[0].channels, sdpFmtpLine: codecs[0].sdpFmtpLine });
        var sendSel = !sel || sel === ss.track, recvSel = !sel || sel === rs.track;
        if (ss.track && s.connected && /send/.test(ts.currentDirection || '') && sendSel) {
            add({ id: 'OT' + i, type: 'outbound-rtp', kind: ts.kind, ssrc: ss.ssrc || 1, transportId: 'T01', codecId: cid, mid: ts.mid, packetsSent: 1, bytesSent: 100, headerBytesSent: 12, retransmittedPacketsSent: 0, retransmittedBytesSent: 0, targetBitrate: 0, totalPacketSendDelay: 0, nackCount: 0, mediaSourceId: 'SO' + i, remoteId: 'RI' + i, active: true });
            add({ id: 'SO' + i, type: 'media-source', kind: ts.kind, trackIdentifier: slots(ss.track).id });
            add({ id: 'RI' + i, type: 'remote-inbound-rtp', kind: ts.kind, ssrc: ss.ssrc || 1, transportId: 'T01', codecId: cid, packetsLost: 0, jitter: 0, localId: 'OT' + i, roundTripTime: 0, totalRoundTripTime: 0, fractionLost: 0, roundTripTimeMeasurements: 1 });
        }
        if (s.connected && /recv/.test(ts.currentDirection || '') && recvSel) {
            add({ id: 'IT' + i, type: 'inbound-rtp', kind: ts.kind, ssrc: 1 + i, transportId: 'T01', codecId: cid, mid: ts.mid, trackIdentifier: slots(rs.track).id, packetsReceived: 1, bytesReceived: 100, headerBytesReceived: 12, packetsLost: 0, jitter: 0, jitterBufferDelay: 0, jitterBufferEmittedCount: 1, lastPacketReceivedTimestamp: now, remoteId: 'RO' + i });
            add({ id: 'RO' + i, type: 'remote-outbound-rtp', kind: ts.kind, ssrc: 1 + i, transportId: 'T01', codecId: cid, packetsSent: 1, bytesSent: 100, localId: 'IT' + i, remoteTimestamp: now, reportsSent: 1, roundTripTimeMeasurements: 0, totalRoundTripTime: 0 });
        }
    });
    /* (the rest of each type's members webrtc-stats lists, at their starting values: nothing decoded, encoded or lost here) */
    var EXTRA = {
        'inbound-rtp': { framesDecoded: 0, keyFramesDecoded: 0, framesRendered: 0, framesDropped: 0, frameWidth: 0, frameHeight: 0, framesPerSecond: 0,
            qpSum: 0, totalDecodeTime: 0, totalInterFrameDelay: 0, totalSquaredInterFrameDelay: 0, pauseCount: 0, totalPausesDuration: 0, freezeCount: 0,
            totalFreezesDuration: 0, packetsDiscarded: 0, fecPacketsReceived: 0, fecPacketsDiscarded: 0, nackCount: 0, firCount: 0, pliCount: 0,
            totalProcessingDelay: 0, estimatedPlayoutTimestamp: now, jitterBufferTargetDelay: 0, jitterBufferMinimumDelay: 0, totalSamplesReceived: 0,
            concealedSamples: 0, silentConcealedSamples: 0, concealmentEvents: 0, insertedSamplesForDeceleration: 0, removedSamplesForAcceleration: 0,
            audioLevel: 0, totalAudioEnergy: 0, totalSamplesDuration: 0, framesReceived: 0, decoderImplementation: 'unknown', playoutId: 'PO01',
            powerEfficientDecoder: false, framesAssembledFromMultiplePackets: 0, totalAssemblyTime: 0, retransmittedPacketsReceived: 0,
            retransmittedBytesReceived: 0, totalCorruptionProbability: 0, totalSquaredCorruptionProbability: 0, corruptionMeasurements: 0,
            packetsReceivedWithEct1: 0, packetsReceivedWithCe: 0, packetsReportedAsLost: 0, packetsReportedAsLostButRecovered: 0 },
        'outbound-rtp': { encodingIndex: 0, frameWidth: 0, frameHeight: 0, framesPerSecond: 0, framesSent: 0, hugeFramesSent: 0, framesEncoded: 0,
            keyFramesEncoded: 0, qpSum: 0, psnrSum: {}, psnrMeasurements: 0, totalEncodeTime: 0, qualityLimitationReason: 'none',
            qualityLimitationDurations: { none: 0, cpu: 0, bandwidth: 0, other: 0 }, qualityLimitationResolutionChanges: 0, firCount: 0, pliCount: 0,
            encoderImplementation: 'unknown', powerEfficientEncoder: false, scalabilityMode: 'L1T1', packetsSentWithEct1: 0 },
        'remote-inbound-rtp': { packetsWithBleachedEct1Marking: 0, packetsReceived: 1, packetsReceivedWithEct1: 0, packetsReceivedWithCe: 0,
            packetsReportedAsLost: 0, packetsReportedAsLostButRecovered: 0 },
        'remote-outbound-rtp': { roundTripTime: 0 },
        'media-source': { audioLevel: 0, totalAudioEnergy: 0, totalSamplesDuration: 0, width: 0, height: 0, frames: 0, framesPerSecond: 0 },
        'transport': { iceLocalUsernameFragment: s.ufrag || '', tlsVersion: 'FEFD', dtlsCipher: 'TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256',
            srtpCipher: 'AES_CM_128_HMAC_SHA1_80', selectedCandidatePairChanges: 1, ccfbMessagesSent: 0, ccfbMessagesReceived: 0 },
        'candidate-pair': { packetsSent: 0, packetsReceived: 0, availableOutgoingBitrate: 0 }
    };
    var anyAudioIn = false, rtx = 1000;
    m.forEach(function (o) {
        var ex = EXTRA[o.type];
        if (ex) Object.keys(ex).forEach(function (k) { if (o[k] === undefined) o[k] = ex[k]; });
        if (o.type === 'inbound-rtp' || o.type === 'outbound-rtp') o.rtxSsrc = rtx++;
        if (o.type === 'inbound-rtp' && o.kind === 'audio') anyAudioIn = true;
    });
    /* (an audio receiver's playout: its media-playout object) */
    if (anyAudioIn) add({ id: 'PO01', type: 'media-playout', kind: 'audio', synthesizedSamplesDuration: 0, synthesizedSamplesEvents: 0,
                          totalSamplesDuration: 0, totalPlayoutDelay: 0, totalSamplesCount: 0 });
    m.forEach(function (o) { Object.keys(o).forEach(function (k) { if (o[k] === undefined) delete o[k]; }); });
    return R.create('RTCStatsReport', { map: m });
}

/* ================================================================ install */
R = __cyberIdlInstall(global, impl);
/* (RTCStatsReport: a readonly maplike) */
if (R.made.RTCStatsReport) (function () {
    var P = R.made.RTCStatsReport.prototype, mp = function (o) { var s = R.slots(o); if (!s || !s.map) throw TE('Illegal invocation'); return s.map; };
    var def = function (k, f, len) { Object.defineProperty(f, 'name', { value: k }); Object.defineProperty(f, 'length', { value: len }); Object.defineProperty(P, k, { value: f, writable: true, enumerable: true, configurable: true }); };
    def('get', function (k) { return mp(this).get(String(k)); }, 1);
    def('has', function (k) { return mp(this).has(String(k)); }, 1);
    def('keys', function () { return mp(this).keys(); }, 0);
    def('values', function () { return mp(this).values(); }, 0);
    def('entries', function () { return mp(this).entries(); }, 0);
    def('forEach', function (cb, thisArg) { var self = this; mp(this).forEach(function (v, k) { cb.call(thisArg, v, k, self); }); }, 1);
    Object.defineProperty(P, Symbol.iterator, { value: P.entries, writable: true, configurable: true });
    var sg = function () { return mp(this).size; };
    Object.defineProperty(sg, 'name', { value: 'get size' });
    Object.defineProperty(P, 'size', { get: sg, enumerable: true, configurable: true });
})();
/* (navigator.mediaDevices) */
if (R.made.MediaDevices) (function () {
    var md = R.create('MediaDevices', { granted: false });
    var N = global.Navigator, proto = N && N.prototype;
    if (!proto && global.navigator) proto = Object.getPrototypeOf(global.navigator);
    if (!proto) return;
    try { if (global.navigator && Object.getOwnPropertyDescriptor(global.navigator, 'mediaDevices')) delete global.navigator.mediaDevices; } catch (e) { }
    var get = function () { return md; };
    Object.defineProperty(get, 'name', { value: 'get mediaDevices' });
    Object.defineProperty(proto, 'mediaDevices', { get: get, enumerable: true, configurable: true });
})();
/* (a transferred track, platform_api.js wire: the source ended without an event; one arriving here: a track as it was) */
Object.defineProperty(global, '__cyberMstDetach', { configurable: true, value: function (t) {
    var s = slots(t);
    if (!s || !s.kind) return false;
    s.readyState = 'ended';
    if (s.onstop) { try { s.onstop(); } catch (e) { } }
} });
Object.defineProperty(global, '__cyberMstIn', { configurable: true, value: function (snap) {
    if (!R.made.MediaStreamTrack || !snap || (snap.kind !== 'audio' && snap.kind !== 'video')) return null;
    var t = newTrack(snap.kind, { label: snap.label, muted: snap.muted, constraints: snap.constraints || {} });
    var s = slots(t);
    s.id = snap.id; s.enabled = !!snap.enabled; s.readyState = snap.readyState === 'ended' ? 'ended' : 'live';
    s.contentHint = snap.contentHint || '';
    if (snap.settings) s.settings = JSON.parse(JSON.stringify(snap.settings));
    return t;
} });
/* (track.stats: a getter of its own, mediacapture-extensions' partial interface is another bundle's) */
if (R.made.MediaStreamTrack) (function () {
    var P = R.made.MediaStreamTrack.prototype;
    if (Object.getOwnPropertyDescriptor(P, 'stats')) return;
    var g = function () { var s = slots(this); if (!s || !s.kind) throw TE('Illegal invocation'); return trackStats(s); };
    Object.defineProperty(g, 'name', { value: 'get stats' });
    Object.defineProperty(P, 'stats', { get: g, enumerable: true, configurable: true });
})();
/* (tracks for the other APIs: web audio's destination stream, a canvas's captureStream) */
/* (a track's audio feed, a MediaStreamAudioDestinationNode's (webaudio_impl2.js): set, or got with the track's state) */
Object.defineProperty(global, '__cyberTrackFeed', { configurable: true, value: function (t, feed) {
    var s;
    try { s = slots(t); } catch (e) { return null; }
    if (!s || !s.kind) return null;
    if (feed !== undefined) { s.feed = feed; return null; }
    return { feed: s.feed || null, live: s.readyState === 'live', enabled: !!s.enabled };
} });
Object.defineProperty(global, '__cyberNewTrack', { configurable: true, value: function (kind, label) { var t = newTrack(kind, { label: label }); slots(t).settings = kind === 'audio' ? { sampleRate: 48000, channelCount: 2 } : {}; return t; } });
/* (the canvas a video track shows: a captureStream's, or for a received track the one the peer's sender track shows) */
Object.defineProperty(global, '__cyberTrackCanvas', { configurable: true, value: function (t) {
    for (var hops = 0; t && hops < 8; hops++) {
        var s;
        try { s = slots(t); } catch (e) { return null; }
        if (!s) return null;
        if (s.canvas) return s.canvas;
        var rs = s.recv, pc = rs && rs.pc, peer = pc && pc.peer, ts = rs && rs.transceiver;
        if (!peer || !ts || ts.mid === null || ts.mid === undefined) return null;
        t = null;
        for (var i = 0; i < peer.transceivers.length; i++) {
            var pt = slots(peer.transceivers[i]);
            if (pt.mid === ts.mid && !pt.stopped) { t = slots(pt.sender).track; break; }
        }
    }
    return null;
} });
Object.defineProperty(global, '__cyberCanvasStream', { configurable: true, value: function (canvas, fps) {
    if (fps !== undefined && (Number(fps) < 0 || isNaN(Number(fps)))) throw DE('NotSupportedError', "Failed to execute 'captureStream' on 'HTMLCanvasElement': Given frame rate is not supported.");
    var t = newTrack('video', { label: '' });
    var s = slots(t);
    s.settings = { width: canvas.width, height: canvas.height, frameRate: fps === undefined ? 60 : Number(fps), deviceId: '', groupId: '' };
    s.canvas = canvas;
    if (global.CanvasCaptureMediaStreamTrack) Object.setPrototypeOf(t, global.CanvasCaptureMediaStreamTrack.prototype);
    return makeStream([t]);
} });
/* (legacy aliases browsers have) */
/* ---- WebRTC Encoded Transform: RTCRtpSender/RTCRtpReceiver.transform, and the encoded frames a connection carries for
 * the transforms set (idl_apis3_impl.js __cyberEnc): every 20 ms, a sender's track's next frame to its transform (or,
 * with none, straight to the remote receiver), what the sender's transformer writes to the remote receiver's ---- */
(function () {
    var active = [];
    var timer = null, tick = 0;
    var api = function () { return global.__cyberEnc || null; };
    var remoteReceiverOf = function (ss) {
        var pc = ss.pc, peer = pc && pc.peer, ts = ss.transceiver;
        if (!peer || !ts || ts.mid === null || ts.mid === undefined) return null;
        for (var i = 0; i < peer.transceivers.length; i++) {
            var pt = slots(peer.transceivers[i]);
            if (pt.mid === ts.mid && !pt.stopped) return slots(pt.receiver);
        }
        return null;
    };
    var remoteSenderOf = function (rs) {
        var pc = rs.pc, peer = pc && pc.peer, ts = rs.transceiver;
        if (!peer || !ts || ts.mid === null || ts.mid === undefined) return null;
        for (var i = 0; i < peer.transceivers.length; i++) {
            var pt = slots(peer.transceivers[i]);
            if (pt.mid === ts.mid && !pt.stopped) return slots(pt.sender);
        }
        return null;
    };
    var nextFrame = function (ss) {
        var e = ss.enc || (ss.enc = { ssrc: (Math.random() * 0xffffffff) >>> 0 || 1, n: 0, rtp: (Math.random() * 0x7fffffff) >>> 0, seq: 1, key: true });
        var kind = ss.kind, codecs = ss.transceiver && ss.transceiver.negotiatedCodecs || [];
        var c = codecs[0] || { payloadType: kind === 'video' ? 96 : 111, mimeType: kind === 'video' ? 'video/VP8' : 'audio/opus' };
        e.n++;
        e.rtp = (e.rtp + (kind === 'video' ? 3600 : 960)) >>> 0;
        var key = kind === 'video' && (e.key || e.n % 100 === 1);
        e.key = false;
        var len = kind === 'video' ? (key ? 400 : 120) : 60, bytes = new Uint8Array(len);
        for (var i = 0; i < len; i++) bytes[i] = (e.n * 31 + i * 7) & 255;
        var now = global.performance ? global.performance.now() : Date.now();
        var meta = { synchronizationSource: e.ssrc, payloadType: c.payloadType, contributingSources: [], rtpTimestamp: e.rtp, mimeType: c.mimeType,
                     captureTime: now };
        if (kind === 'video') {
            var st = ss.track ? slots(ss.track).settings || {} : {};
            meta.frameId = e.n; meta.dependencies = key ? [] : [e.n - 1]; meta.width = st.width || 640; meta.height = st.height || 480;
            meta.spatialIndex = 0; meta.temporalIndex = 0; meta.timestamp = Math.round(now * 1000);
        } else meta.audioLevel = 0.5;
        return { kind: kind, type: kind === 'video' ? (key ? 'key' : 'delta') : undefined, bytes: bytes, meta: meta, timestamp: e.rtp };
    };
    /* (on the wire: the receiving side's metadata, its sequence number, receive time, sender's capture time offset) */
    var received = function (spec, rs) {
        var m = JSON.parse(JSON.stringify(spec.meta || {}));
        delete m.captureTime;
        m.receiveTime = global.performance ? global.performance.now() : Date.now();
        m.senderCaptureTimeOffset = 0;
        if (spec.kind === 'audio') { var e = rs.encRx || (rs.encRx = { seq: 1 }); m.sequenceNumber = e.seq++; }
        return { kind: spec.kind, type: spec.type, bytes: spec.bytes, meta: m, timestamp: spec.timestamp };
    };
    /* (what a sender's transformer wrote: to the remote receiver once it is there with its transform, held a while till then
     * as if in flight) */
    var deliver = function (ss, spec) {
        var rs = remoteReceiverOf(ss), a = api();
        if (!a) return;
        if (rs && rs.transform && !(ss.encHeld && ss.encHeld.length)) { a.push(rs.transform, received(spec, rs)); return; }
        var h = ss.encHeld || (ss.encHeld = []);
        if (h.length < 100) h.push({ spec: spec, at: Date.now() });
        if (!timer) timer = global.setTimeout(run, 20);
    };
    var flushHeld = function (ss) {
        var h = ss.encHeld;
        if (!h || !h.length) return;
        var rs = remoteReceiverOf(ss), a = api();
        if (rs && rs.transform && a) { ss.encHeld = []; h.forEach(function (x) { a.push(rs.transform, received(x.spec, rs)); }); return; }
        var now = Date.now();
        ss.encHeld = h.filter(function (x) { return now - x.at < 3000; });
    };
    var run = function () {
        timer = null;
        var a = api();
        if (!a) return;
        active.forEach(function (x) { if (x.side === 'sender') flushHeld(x.s); });
        active = active.filter(function (x) { return x.s.transform || (x.s.encHeld && x.s.encHeld.length); });
        if (!active.length) return;
        tick++;
        active.forEach(function (x) {
            var s = x.s;
            if (!s.transform) return;
            if (x.side === 'sender') {
                var pc = s.pc;
                if (!pc || !pc.connected || pc.closed || !s.track || slots(s.track).readyState !== 'live') return;
                if (s.kind === 'video' && tick % 2) return;
                a.push(s.transform, nextFrame(s));
            } else {
                /* (a receiver with a transform whose remote sender has none: that sender's frames straight to it) */
                var rsnd = remoteSenderOf(s);
                if (!rsnd || rsnd.transform || !rsnd.pc || !rsnd.pc.connected || rsnd.pc.closed || !rsnd.track || slots(rsnd.track).readyState !== 'live') return;
                if (s.kind === 'video' && tick % 2) return;
                a.push(s.transform, received(nextFrame(rsnd), s));
            }
        });
        timer = global.setTimeout(run, 20);
    };
    var defT = function (C, side) {
        if (!C || Object.getOwnPropertyDescriptor(C.prototype, 'transform')) return;
        var g = function () { var s = slots(this); if (!s || !s.pc) throw TE('Illegal invocation'); return s.transform || null; };
        var st = function (v) {
            var s = slots(this);
            if (!s || !s.pc) throw TE('Illegal invocation');
            if (v === undefined) v = null;
            var a = api();
            if (v !== null && !(a && a.isTransform(v))) throw TE("Failed to set the 'transform' property on '" + (side === 'sender' ? 'RTCRtpSender' : 'RTCRtpReceiver') + "': The provided value is not of type 'RTCRtpScriptTransform'.");
            if (v === (s.transform || null)) return;
            if (v !== null && a.inUse(v)) throw DE('InvalidStateError', "Failed to set the 'transform' property: The transform is already in use.");
            if (s.transform && a) a.detach(s.transform);
            s.transform = v;
            if (!v) return;
            var info = { side: side, kind: s.kind };
            if (side === 'sender') {
                info.out = function (spec) { deliver(s, spec); };
                info.onKeyFrame = function () { if (s.enc) s.enc.key = true; };
            } else {
                info.out = function () { };
                info.onKeyRequest = function () { var rsnd = remoteSenderOf(s); if (rsnd) { if (rsnd.enc) rsnd.enc.key = true; if (rsnd.transform) a.keyRequest(rsnd.transform); } };
            }
            a.attach(v, info);
            active.push({ s: s, side: side });
            if (!timer) timer = global.setTimeout(run, 20);
        };
        Object.defineProperty(g, 'name', { value: 'get transform' });
        Object.defineProperty(st, 'name', { value: 'set transform' });
        Object.defineProperty(C.prototype, 'transform', { get: g, set: st, enumerable: true, configurable: true });
    };
    defT(R.made.RTCRtpSender, 'sender');
    defT(R.made.RTCRtpReceiver, 'receiver');
    /* (getSynchronizationSources: while connected and the remote sender has a live track, its packets "arriving" now) */
    if (impl.RTCRtpReceiver) impl.RTCRtpReceiver.getSynchronizationSources = function (self, a, s) {
        var rsnd = remoteSenderOf(s);
        if (!s.pc || !s.pc.connected || s.pc.closed || !rsnd || !rsnd.track || slots(rsnd.track).readyState !== 'live') return [];
        var e = rsnd.enc || (rsnd.enc = { ssrc: (Math.random() * 0xffffffff) >>> 0 || 1, n: 0, rtp: (Math.random() * 0x7fffffff) >>> 0, seq: 1, key: true });
        var P = global.performance, now = P ? P.timeOrigin + P.now() : Date.now();
        var rate = s.kind === 'video' ? 90 : 48;
        var o = { timestamp: Math.floor(now), source: e.ssrc, rtpTimestamp: (e.rtp + Math.floor((P ? P.now() : 0) * rate)) >>> 0 };
        if (s.kind === 'audio') o.audioLevel = 0.5;
        return [o];
    };
})();
