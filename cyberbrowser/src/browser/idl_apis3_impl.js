/*
 * idl_apis3_impl.js - the interfaces tools/idl_gen.js makes of idl_apis3's IDL files (WebXR, Web MIDI, Bluetooth, USB,
 * HID, WebTransport and the rest) with no device or network behind them.  WebTransport: there is no HTTP/3 here, so a
 * session never connects; its ready and closed promises reject as a failed connection's do.
 * tools/idl_apis_build.js idl_apis3 makes idl_apis3.js of it.
 */
(function () {
var TE = function (m) { return new TypeError(m); };
var DE = function (name, m) { return new global.DOMException(m, name); };
var R = null;
var quiet = function (p) { p.catch(function () { }); return p; };
var impl = {
    WebTransportError: {
        parentArgs: function (a) { return [a.length > 0 && a[0] !== undefined ? String(a[0]) : '', 'WebTransportError']; },
        construct: function (self, a, s) {
            var o = a[1] === undefined || a[1] === null ? {} : a[1];
            s.source = o.source === undefined ? 'stream' : String(o.source);
            s.streamErrorCode = o.streamErrorCode === undefined || o.streamErrorCode === null ? null : o.streamErrorCode >>> 0;
        }
    },
    WebTransport: {
        construct: function (self, a, s) {
            var u;
            try { u = new global.URL(String(a[0])); } catch (e) { throw DE('SyntaxError', "Failed to construct 'WebTransport': The URL '" + a[0] + "' is invalid."); }
            if (u.protocol !== 'https:') throw DE('SyntaxError', "Failed to construct 'WebTransport': The URL's scheme must be 'https'.");
            if (u.hash) throw DE('SyntaxError', "Failed to construct 'WebTransport': The URL contains a fragment identifier.");
            var o = a[1] === undefined || a[1] === null ? {} : a[1];
            if (o.serverCertificateHashes !== undefined && o.allowPooling) throw DE('NotSupportedError', "Failed to construct 'WebTransport': serverCertificateHashes and allowPooling can't both be set.");
            var cc = o.congestionControl === undefined ? 'default' : String(o.congestionControl);
            s.reliability = 'pending';
            s.congestionControl = cc;
            s.anticipatedConcurrentIncomingUnidirectionalStreams = o.anticipatedConcurrentIncomingUnidirectionalStreams === undefined ? null : o.anticipatedConcurrentIncomingUnidirectionalStreams;
            s.anticipatedConcurrentIncomingBidirectionalStreams = o.anticipatedConcurrentIncomingBidirectionalStreams === undefined ? null : o.anticipatedConcurrentIncomingBidirectionalStreams;
            s.responseHeaders = null;
            s.protocol = '';
            s.state = 'connecting';
            var fail, failClosed, failDrain;
            s.ready = quiet(new Promise(function (res, rej) { fail = rej; }));
            s.closed = quiet(new Promise(function (res, rej) { failClosed = rej; }));
            s.draining = quiet(new Promise(function (res, rej) { failDrain = rej; }));
            var RS = global.ReadableStream, WS = global.WritableStream;
            s.incomingBidirectionalStreams = RS ? new RS() : null;
            s.incomingUnidirectionalStreams = RS ? new RS() : null;
            s.datagrams = R.create('WebTransportDatagramDuplexStream', {
                readable: RS ? new RS() : null, writable: WS ? new WS() : null, maxDatagramSize: 1024,
                incomingMaxAge: null, outgoingMaxAge: null, incomingHighWaterMark: 1, outgoingHighWaterMark: 1,
                incomingMaxBufferedDatagrams: 1, outgoingMaxBufferedDatagrams: 1
            });
            global.setTimeout(function () {
                if (s.state !== 'connecting') return;
                s.state = 'failed';
                var err = function () { return new global.WebTransportError('Opening handshake failed.', { source: 'session' }); };
                fail(err()); failClosed(err()); failDrain(err());
            }, 0);
        },
        static_get_supportsReliableOnly: function () { return false; },
        getStats: function (self, a, s) { return Promise.reject(DE('InvalidStateError', "Failed to execute 'getStats' on 'WebTransport': The session is not connected.")); },
        exportKeyingMaterial: function (self, a, s) { return Promise.reject(DE('InvalidStateError', "Failed to execute 'exportKeyingMaterial' on 'WebTransport': The session is not connected.")); },
        createBidirectionalStream: function (self, a, s) { return Promise.reject(DE('InvalidStateError', "Failed to execute 'createBidirectionalStream' on 'WebTransport': The session is not connected.")); },
        createUnidirectionalStream: function (self, a, s) { return Promise.reject(DE('InvalidStateError', "Failed to execute 'createUnidirectionalStream' on 'WebTransport': The session is not connected.")); },
        createSendGroup: function (self, a, s) {
            if (s.state === 'closed' || s.state === 'failed') throw DE('InvalidStateError', "Failed to execute 'createSendGroup' on 'WebTransport': The session is closed.");
            return R.create('WebTransportSendGroup', {});
        },
        close: function (self, a, s) { if (s.state === 'connecting') s.state = 'closed'; }
    },
    WebTransportDatagramDuplexStream: {
        createWritable: function (self, a, s) { return R.create('WebTransportDatagramsWritable', { sendGroup: null, sendOrder: 0 }); }
    }
};
R = __cyberIdlInstall(global, impl);
})();
