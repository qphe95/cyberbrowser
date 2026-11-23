/*
 * idl_apis2_impl.js - the interfaces tools/idl_gen.js makes of interfaces/{geolocation, touch-events, clipboard-apis,
 * credential-management, payment-request, presentation-api, web-nfc, entries-api, compute-pressure, shape-detection-api,
 * background-fetch, contact-picker, idle-detection, screen-wake-lock, keyboard-lock, the sensors, battery-status,
 * remote-playback, serial, push-api, storage-buckets, badging}.idl, with no device behind any of them: what they do is
 * not supported (NotSupportedError), what they hold is their slots.  tools/idl_apis_build.js idl_apis2 makes
 * idl_apis2.js of it.
 */
var R2 = null;
/* (Device Orientation and Motion events from the virtual sensors: a window listener's type started once; a type none
 * of whose sensors can read fires one event of nulls, DeviceOrientation 4.x "fire a ... event") */
Object.defineProperty(global, '__cyberDeviceStart', { configurable: true, value: function (type) {
    var r1 = function (v) { return v === null || v === undefined ? null : Math.round(Number(v) * 10) / 10; };
    var hiddenNow = function () { return !!(global.document && global.document.hidden); };
    var permOk = function (names) { var g = global.__cyberPermissionGet; return !names.some(function (n) { return typeof g === 'function' && g(n) === 'denied'; }); };
    global.setTimeout(function () {
        if (type === 'devicemotion') {
            var parts = ['accelerometer', 'linear-acceleration', 'gyroscope'], latest = {}, pending = false, any = false;
            var ok = permOk(['accelerometer', 'gyroscope']);
            var fire = function () {
                pending = false;
                if (hiddenNow()) return;
                var a = latest['linear-acceleration'], g = latest.accelerometer, w = latest.gyroscope;
                var deg = function (v) { return v === null || v === undefined ? null : Math.round(Number(v) * 1800 / Math.PI) / 10; };
                var init = {
                    acceleration: a ? { x: r1(a.x), y: r1(a.y), z: r1(a.z) } : null,
                    accelerationIncludingGravity: g ? { x: r1(g.x), y: r1(g.y), z: r1(g.z) } : null,
                    rotationRate: w ? { alpha: deg(w.x), beta: deg(w.y), gamma: deg(w.z) } : null,
                    interval: 16 };
                global.dispatchEvent(new global.DeviceMotionEvent('devicemotion', init));
            };
            if (ok) parts.forEach(function (p) {
                var rec = SENS.types[p];
                if (!rec || rec.connected === false) return;
                any = true;
                if (rec.reading) latest[p] = rec.reading;
                if (rec.clients.some(function (c) { return c.dev === type && c.realm === global; })) return;
                rec.clients.push({ dev: type, realm: global, freq: 60, deliver: function (raw) { latest[p] = raw; if (!pending) { pending = true; global.setTimeout(fire, 0); } } });
            });
            if (any && Object.keys(latest).length && !pending) { pending = true; global.setTimeout(fire, 0); }
            if (!any) global.dispatchEvent(new global.DeviceMotionEvent('devicemotion', { acceleration: null, accelerationIncludingGravity: null, rotationRate: null, interval: 16 }));
            return;
        }
        var absolute = type === 'deviceorientationabsolute';
        var sensorType = absolute ? 'absolute-orientation' : 'relative-orientation';
        var rec = SENS.types[sensorType];
        /* (deviceorientation with no relative orientation: the absolute one's, if there is one) */
        if (!absolute && (!rec || rec.connected === false)) { var ab = SENS.types['absolute-orientation']; if (ab && ab.connected !== false) { rec = ab; absolute = true; } }
        var names = absolute ? ['accelerometer', 'gyroscope', 'magnetometer'] : ['accelerometer', 'gyroscope'];
        if (!rec || rec.connected === false || !permOk(names)) {
            global.dispatchEvent(new global.DeviceOrientationEvent(type, { alpha: null, beta: null, gamma: null, absolute: absolute }));
            return;
        }
        var dev = function (raw) {
            if (hiddenNow()) return;
            global.dispatchEvent(new global.DeviceOrientationEvent(type, { alpha: r1(raw.alpha), beta: r1(raw.beta), gamma: r1(raw.gamma), absolute: absolute }));
        };
        if (!rec.clients.some(function (c) { return c.dev === type && c.realm === global; })) rec.clients.push({ dev: type, realm: global, freq: 60, deliver: dev });
        if (rec.reading) dev(rec.reading);
    }, 0);
} });
/* (testdriver's virtual sensors, testdriver-vendor.js) */
Object.defineProperty(global, '__cyberSensors', { configurable: true, value: {
    create: function (type, p) {
        p = p || {};
        var old = SENS.types[type];
        SENS.types[type] = { connected: p.connected !== false, min: typeof p.minSamplingFrequency === 'number' ? p.minSamplingFrequency : undefined,
            max: typeof p.maxSamplingFrequency === 'number' ? p.maxSamplingFrequency : undefined, reading: null, time: 0, clients: old ? old.clients : [] };
    },
    update: function (type, reading) {
        var rec = SENS.types[type];
        if (!rec) throw new Error('no virtual sensor of type ' + type);
        rec.reading = reading;
        rec.time = global.performance.now();
        rec.clients.slice().forEach(function (c) { var t = rec.time; global.setTimeout(function () { c.deliver(reading, t); }, 0); });
    },
    remove: function (type) { delete SENS.types[type]; },
    info: function (type) {
        var rec = SENS.types[type];
        if (!rec) throw new Error('no virtual sensor of type ' + type);
        return { requestedSamplingFrequency: sensorFreq(rec) };
    }
} });
/* ================================================================ Compute Pressure: readings from the virtual sources
 * testdriver makes (__cyberPressure; shared by the realms of a heap), none from the machine */
var PR = (function () {
    var SH = global.__cyberShared && typeof global.__cyberShared === 'object' ? global.__cyberShared : {};
    return SH.pressure || (SH.pressure = { sources: {}, observers: [] });
})();
var P_SOURCES = ['cpu'], P_STATES = ['nominal', 'fair', 'serious', 'critical'];
var pDE = function (name, m) { return new global.DOMException(m, name); };
var pDeliver = function (source, state, est, only) {
    PR.observers.slice().forEach(function (d) {
        if (!d.sources[source] || (only && d !== only)) return;
        var t = d.now(), last = d.last[source];
        if (last && last.state === state && last.est === est) return;
        if (last && t - last.time < d.sources[source].interval) return;
        var r = d.make({ source: source, state: state, ownContributionEstimate: est, time: t });
        d.last[source] = { state: state, est: est, time: t };
        d.queue.push(r);
        if (d.scheduled) return;
        d.scheduled = true;
        d.later(function () {
            d.scheduled = false;
            if (!d.queue.length) return;
            var list = d.queue;
            d.queue = [];
            try { d.cb.call(d.self, list, d.self); } catch (e) { if (typeof global.reportError === 'function') global.reportError(e); }
        }, 0);
    });
};
var pUnlink = function (d) { var at = PR.observers.indexOf(d); if (at >= 0) PR.observers.splice(at, 1); };
var pKnown = null;
/* (ClipboardItem's representation types: a MIME type (its essence a type/subtype of tokens), or "web " and one with no
 * parameters, a web custom format) */
var CB_TOKEN = /^[!#$%&'*+.^_`|~0-9A-Za-z-]+\/[!#$%&'*+.^_`|~0-9A-Za-z-]+$/;
var cbMimeOk = function (t, params) {
    var semi = t.indexOf(';');
    if (semi >= 0 && !params) return false;
    var ess = (semi >= 0 ? t.slice(0, semi) : t).replace(/[\t\n\r ]+$/, '');
    return CB_TOKEN.test(ess);
};
var cbTypeOk = function (t) { return cbMimeOk(t.slice(0, 4) === 'web ' ? t.slice(4) : t, true); };
var CB_SUPPORTED = ['text/plain', 'text/html', 'image/png', 'text/uri-list', 'image/svg+xml'];
/* ================================================================ Generic Sensor API: the virtual sensors testdriver
 * makes (__cyberSensors: create, update, remove, info; shared by the realms of a heap), none from the machine */
var SENS = (function () {
    var SH = global.__cyberShared && typeof global.__cyberShared === 'object' ? global.__cyberShared : {};
    return SH.sensors || (SH.sensors = { types: {} });
})();
var SENSOR_TYPE = { Accelerometer: 'accelerometer', LinearAccelerationSensor: 'linear-acceleration', GravitySensor: 'gravity',
    Gyroscope: 'gyroscope', Magnetometer: 'magnetometer', UncalibratedMagnetometer: 'uncalibrated-magnetometer',
    AbsoluteOrientationSensor: 'absolute-orientation', RelativeOrientationSensor: 'relative-orientation', AmbientLightSensor: 'ambient-light' };
/* (the permissions a type's readings need, and the permissions policy features its construction does) */
var SENSOR_PERMS = { accelerometer: ['accelerometer'], 'linear-acceleration': ['accelerometer'], gravity: ['accelerometer'],
    gyroscope: ['gyroscope'], magnetometer: ['magnetometer'], 'uncalibrated-magnetometer': ['magnetometer'],
    'absolute-orientation': ['accelerometer', 'gyroscope', 'magnetometer'], 'relative-orientation': ['accelerometer', 'gyroscope'],
    'ambient-light': ['ambient-light-sensor'] };
var sensorFreq = function (rec) {
    if (!rec || !rec.clients.length) return 0;
    var f = 0;
    rec.clients.forEach(function (c) { if (c.freq > f) f = c.freq; });
    return f;
};
var sensorClamp = function (rec, f) {
    f = Math.min(f, 60);
    if (rec && typeof rec.max === 'number') f = Math.min(f, rec.max);
    if (rec && typeof rec.min === 'number') f = Math.max(f, rec.min);
    if (!(f > 0)) f = rec && typeof rec.min === 'number' ? rec.min : 1;
    return f;
};
/* (a raw reading as the type gives it to script: rounded, as browsers do for privacy; null: not one to report) */
var sensorProcess = function (type, raw, s) {
    var r1 = function (v) { return Math.round(Number(v) * 10) / 10; };
    if (!raw || typeof raw !== 'object') return null;
    switch (type) {
    case 'gyroscope': {
        var g = function (v) { var d = Math.round(Number(v) * 1800 / Math.PI) / 10; return d * Math.PI / 180; };
        return { x: g(raw.x), y: g(raw.y), z: g(raw.z) };
    }
    case 'ambient-light': {
        var lux = Number(raw.illuminance);
        /* (a value too near the last reported one, or rounding to the same: none) */
        if (s.lastRaw !== undefined && Math.abs(lux - s.lastRaw) < 25) return null;
        var rounded = Math.round(lux / 50) * 50;
        if (s.reading && s.reading.illuminance === rounded) return null;
        s.lastRaw = lux;
        return { illuminance: rounded };
    }
    case 'absolute-orientation': case 'relative-orientation': {
        /* (Euler angles in degrees to a quaternion, Orientation Sensor "create a quaternion from Euler angles") */
        var rad = Math.PI / 180, a = Number(raw.alpha) * rad / 2, b = Number(raw.beta) * rad / 2, c = Number(raw.gamma) * rad / 2;
        var cx = Math.cos(b), cy = Math.cos(c), cz = Math.cos(a), sx = Math.sin(b), sy = Math.sin(c), sz = Math.sin(a);
        var q = [sx * cy * cz - cx * sy * sz, cx * sy * cz + sx * cy * sz, cx * cy * sz + sx * sy * cz, cx * cy * cz - sx * sy * sz];
        return { quaternion: Object.freeze(q.map(function (v) { return Math.abs(v) < 1e-12 ? 0 : v; })) };
    }
    default:
        return { x: r1(raw.x), y: r1(raw.y), z: r1(raw.z) };
    }
};
var sensorDeliver = function (s, raw, ts) {
    if (s.state !== 'activated') return;
    var doc = global.document;
    /* (a hidden page gets no readings: the last kept, and delivered once it is visible again) */
    if (doc && doc.hidden) {
        s.stash = { raw: raw, ts: ts };
        if (!s.visWait) {
            s.visWait = true;
            doc.addEventListener('visibilitychange', function onv() {
                if (doc.hidden) return;
                doc.removeEventListener('visibilitychange', onv);
                s.visWait = false;
                var st = s.stash;
                s.stash = null;
                if (st) global.setTimeout(function () { sensorDeliver(s, st.raw, st.ts); }, 0);
            });
        }
        return;
    }
    var p = sensorProcess(s.type, raw, s);
    if (!p) return;
    s.reading = p;
    s.ts = ts;
    s.self.dispatchEvent(new global.Event('reading'));
};
var sensorFail = function (s, name, msg) {
    s.state = 'idle';
    var E = global.SensorErrorEvent;
    var err = pDE(name, msg);
    var ev = typeof E === 'function' ? new E('error', { error: err }) : new global.Event('error');
    if (typeof E !== 'function') Object.defineProperty(ev, 'error', { value: err });
    s.self.dispatchEvent(ev);
};
var sensorImpl = function (iname) {
    var type = SENSOR_TYPE[iname];
    return {
        construct: function (self, a, s) {
            var o = a[0];
            if (o !== undefined && o !== null && typeof o !== 'object') throw new TypeError("Failed to construct '" + iname + "': The provided value is not of type 'SensorOptions'.");
            var f;
            if (o && o.frequency !== undefined) {
                f = Number(o.frequency);
                if (!isFinite(f)) throw new TypeError("Failed to construct '" + iname + "': The provided double value is non-finite.");
            }
            if (o && o.referenceFrame !== undefined) {
                var rf = String(o.referenceFrame);
                if (rf !== 'device' && rf !== 'screen') throw new TypeError("Failed to construct '" + iname + "': The provided value '" + rf + "' is not a valid enum value of type LocalCoordinateSystem.");
                s.frame = rf;
            }
            /* (a document whose permissions policy disallows any of the type's features: SecurityError) */
            if (typeof global.__cyberPermissionsPolicyAllows === 'function') {
                (SENSOR_PERMS[type] || []).forEach(function (feat) {
                    if (!global.__cyberPermissionsPolicyAllows(feat)) throw pDE('SecurityError', "Failed to construct '" + iname + "': Access to the feature \"" + feat + "\" is disallowed by permissions policy.");
                });
            }
            s.type = type; s.freq = f; s.state = 'idle'; s.reading = null; s.ts = null; s.self = self;
        },
        get_x: function (self, s) { return s.reading && s.reading.x !== undefined ? s.reading.x : null; },
        get_y: function (self, s) { return s.reading && s.reading.y !== undefined ? s.reading.y : null; },
        get_z: function (self, s) { return s.reading && s.reading.z !== undefined ? s.reading.z : null; },
        get_illuminance: function (self, s) { return s.reading && s.reading.illuminance !== undefined ? s.reading.illuminance : null; }
    };
};
var impl2 = {
    Sensor: {
        get_activated: function (self, s) { return s.state === 'activated'; },
        get_hasReading: function (self, s) { return !!s.reading; },
        get_timestamp: function (self, s) { return s.reading ? s.ts : null; },
        start: function (self, a, s) {
            if (s.state !== 'idle') return;
            s.state = 'activating';
            global.setTimeout(function () {
                if (s.state !== 'activating') return;
                var denied = (SENSOR_PERMS[s.type] || []).some(function (n) { return typeof global.__cyberPermissionGet === 'function' && global.__cyberPermissionGet(n) === 'denied'; });
                if (denied) return sensorFail(s, 'NotAllowedError', 'Permissions to access sensor are not granted.');
                var rec = SENS.types[s.type];
                if (!rec || rec.connected === false) return sensorFail(s, 'NotReadableError', 'Could not connect to a sensor.');
                var client = { freq: sensorClamp(rec, s.freq === undefined ? 10 : s.freq), deliver: function (raw, ts) { sensorDeliver(s, raw, ts); } };
                s.client = client;
                s.rec = rec;
                rec.clients.push(client);
                s.state = 'activated';
                s.lastRaw = undefined;
                /* (the platform sensor's latest reading: this sensor's at once, its reading event after activate) */
                var have = rec.reading ? sensorProcess(s.type, rec.reading, s) : null;
                if (have) { s.reading = have; s.ts = rec.time; }
                self.dispatchEvent(new global.Event('activate'));
                if (have && s.state === 'activated') global.setTimeout(function () { if (s.state === 'activated' && s.reading) self.dispatchEvent(new global.Event('reading')); }, 0);
            }, 0);
        },
        stop: function (self, a, s) {
            if (s.state === 'idle') return;
            if (s.rec && s.client) { var at = s.rec.clients.indexOf(s.client); if (at >= 0) s.rec.clients.splice(at, 1); }
            s.client = null; s.rec = null;
            s.state = 'idle'; s.reading = null; s.ts = null; s.lastRaw = undefined; s.stash = null;
        }
    },
    Accelerometer: sensorImpl('Accelerometer'), LinearAccelerationSensor: sensorImpl('LinearAccelerationSensor'), GravitySensor: sensorImpl('GravitySensor'),
    Gyroscope: sensorImpl('Gyroscope'), Magnetometer: sensorImpl('Magnetometer'), UncalibratedMagnetometer: sensorImpl('UncalibratedMagnetometer'),
    AbsoluteOrientationSensor: sensorImpl('AbsoluteOrientationSensor'), RelativeOrientationSensor: sensorImpl('RelativeOrientationSensor'),
    AmbientLightSensor: sensorImpl('AmbientLightSensor'),
    OrientationSensor: {
        get_quaternion: function (self, s) { return s.reading ? s.reading.quaternion : null; },
        populateMatrix: function (self, a, s) {
            var m = a[0];
            var typed = m instanceof global.Float32Array || m instanceof global.Float64Array;
            var dom = global.DOMMatrix && m instanceof global.DOMMatrix;
            if (!typed && !dom) throw new TypeError("Failed to execute 'populateMatrix' on 'OrientationSensor': The provided value is not of type '(Float32Array or Float64Array or DOMMatrix)'.");
            if (typed && m.length < 16) throw new TypeError("Failed to execute 'populateMatrix' on 'OrientationSensor': Target buffer must have at least 16 elements.");
            if (typed && Object.prototype.toString.call(m.buffer) === '[object SharedArrayBuffer]') throw new TypeError("Failed to execute 'populateMatrix' on 'OrientationSensor': The provided ArrayBufferView value must not be shared.");
            if (!s.reading) throw pDE('NotReadableError', 'Sensor data is not available.');
            var q = s.reading.quaternion, x = q[0], y = q[1], z = q[2], w = q[3];
            var e = [1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w), 0,
                     2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w), 0,
                     2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y), 0,
                     0, 0, 0, 1];
            if (typed) { for (var i = 0; i < 16; i++) m[i] = e[i]; return; }
            var k = ['m11', 'm12', 'm13', 'm14', 'm21', 'm22', 'm23', 'm24', 'm31', 'm32', 'm33', 'm34', 'm41', 'm42', 'm43', 'm44'];
            for (var j = 0; j < 16; j++) m[k[j]] = e[j];
        }
    },
    ClipboardItem: {
        construct: function (self, a, s) {
            if (a.length < 1) throw new TypeError("Failed to construct 'ClipboardItem': 1 argument required, but only 0 present.");
            var items = a[0];
            if (items === null || typeof items !== 'object' || (global.Blob && items instanceof global.Blob))
                throw new TypeError("Failed to construct 'ClipboardItem': The provided value is not of type 'record<DOMString, (DOMString or Blob or Promise<(DOMString or Blob)>)>'.");
            var keys = Object.keys(items);
            if (!keys.length) throw new TypeError("Failed to construct 'ClipboardItem': Empty dictionary argument");
            var map = {};
            keys.forEach(function (k) {
                if (!cbTypeOk(k)) throw new TypeError("Failed to construct 'ClipboardItem': Invalid type '" + k + "'.");
                map[k] = items[k];
            });
            var o = a[1];
            s.presentationStyle = o && typeof o === 'object' && o.presentationStyle !== undefined ? String(o.presentationStyle) : 'unspecified';
            s.items = map;
            s.types = Object.freeze(keys.slice());
        },
        getType: function (self, a, s) {
            if (a.length < 1) return Promise.reject(new TypeError("Failed to execute 'getType' on 'ClipboardItem': 1 argument required, but only 0 present."));
            var t = String(a[0]);
            if (!cbTypeOk(t)) return Promise.reject(new TypeError("Failed to execute 'getType' on 'ClipboardItem': Invalid type '" + t + "'."));
            if (!s.items || !Object.prototype.hasOwnProperty.call(s.items, t))
                return Promise.reject(pDE('NotFoundError', "Failed to execute 'getType' on 'ClipboardItem': The type was not found"));
            return Promise.resolve(s.items[t]).then(function (v) {
                return global.Blob && v instanceof global.Blob ? v : cbBlob([String(v)], t);
            });
        },
        static_supports: function (a) {
            var t = String(a[0]);
            if (t.slice(0, 4) === 'web ') return cbMimeOk(t.slice(4), false);
            return CB_SUPPORTED.indexOf(t) >= 0;
        }
    },
    Serial: {
        getPorts: function () { return Promise.resolve([]); },
        requestPort: function () {
            if (!(typeof global.__cyberTransientActivation === 'function' && global.__cyberTransientActivation())) return Promise.reject(pDE('SecurityError', "Failed to execute 'requestPort' on 'Serial': Must be handling a user gesture to show a permission request."));
            return Promise.reject(pDE('NotFoundError', 'No port selected by the user.'));
        }
    },
    /* (Payment Request: a document the "payment" feature is disabled in can't construct one) */
    PaymentRequest: {
        construct: function (self, a, s) {
            if (typeof global.__cyberPermissionsPolicyAllows === 'function' && !global.__cyberPermissionsPolicyAllows('payment'))
                throw pDE('SecurityError', "Failed to construct 'PaymentRequest': Must be in a top-level browsing context or an iframe needs to specify allow=\"payment\" explicitly.");
        }
    },
    PressureObserver: {
        construct: function (self, a, s) {
            if (typeof a[0] !== 'function') throw new TypeError("Failed to construct 'PressureObserver': parameter 1 is not of type 'Function'.");
            s.cb = a[0]; s.self = self; s.sources = {}; s.last = {}; s.queue = []; s.pending = {};
            s.later = global.setTimeout.bind(global);
            s.now = function () { return global.performance.now(); };
            s.make = function (slots) { return R2.create('PressureRecord', slots); };
        },
        static_get_knownSources: function () { if (!pKnown) pKnown = Object.freeze(P_SOURCES.slice()); return pKnown; },
        observe: function (self, a, d) {
            var source = String(a[0]);
            if (P_SOURCES.indexOf(source) < 0) throw new TypeError("Failed to execute 'observe' on 'PressureObserver': The provided value '" + source + "' is not a valid enum value of type PressureSource.");
            var o = a[1], si = o !== undefined && o !== null ? o.sampleInterval : undefined;
            si = si === undefined ? 0 : Number(si);
            if (!isFinite(si) || si < 0 || si > 4294967295) throw new TypeError("Failed to execute 'observe' on 'PressureObserver': Failed to read the 'sampleInterval' property from 'PressureObserverOptions': Value is outside the 'unsigned long' value range.");
            si = Math.floor(si);
            if (win && global.document && !global.document.defaultView) throw pDE('NotAllowedError', 'Execution context is detached.');
            var vs = PR.sources[source];
            if (vs && vs.supported === false) return Promise.reject(pDE('NotSupportedError', 'The specified source type is not supported.'));
            /* (connected after a task: unobserve or disconnect before then aborts it) */
            return new Promise(function (resolve, reject) {
                var token = {};
                d.pending[source] = { token: token, reject: reject };
                d.later(function () {
                    var p = d.pending[source];
                    if (!p || p.token !== token) return;
                    delete d.pending[source];
                    d.sources[source] = { interval: si };
                    if (PR.observers.indexOf(d) < 0) PR.observers.push(d);
                    resolve(undefined);
                    /* (the source's latest sample: this observer's first change) */
                    var cur = PR.sources[source] && PR.sources[source].last;
                    if (cur) global.setTimeout(function () { if (d.sources[source]) pDeliver(source, cur.state, cur.est, d); }, 0);
                }, 0);
            });
        },
        unobserve: function (self, a, d) {
            var source = String(a[0]);
            if (P_SOURCES.indexOf(source) < 0) throw new TypeError("Failed to execute 'unobserve' on 'PressureObserver': The provided value '" + source + "' is not a valid enum value of type PressureSource.");
            var p = d.pending[source];
            if (p) { delete d.pending[source]; p.reject(pDE('AbortError', 'Called unobserve method.')); }
            delete d.sources[source];
            delete d.last[source];
            d.queue = d.queue.filter(function (r) { return r.source !== source; });
            if (!Object.keys(d.sources).length) pUnlink(d);
        },
        disconnect: function (self, a, d) {
            Object.keys(d.pending).forEach(function (k) { var p = d.pending[k]; delete d.pending[k]; p.reject(pDE('AbortError', 'Called disconnect method.')); });
            d.sources = {}; d.last = {}; d.queue = [];
            pUnlink(d);
        },
        takeRecords: function (self, a, d) { var q = d.queue; d.queue = []; return q; }
    },
    PressureRecord: {
        toJSON: function (self, a, s) { return { source: s.source, state: s.state, ownContributionEstimate: s.ownContributionEstimate, time: s.time }; }
    }
};
/* (RemotePlayback, a media element's media.remote: no remote devices here, so never available; its watches still answer) */
var rpOff = function (s) { return !!(s.el && s.el.hasAttribute && s.el.hasAttribute('disableremoteplayback')); };
impl2.RemotePlayback = {
    get_state: function (self, s) { return s.state || 'disconnected'; },
    watchAvailability: function (self, a, s) {
        if (typeof a[0] !== 'function') return Promise.reject(TE("Failed to execute 'watchAvailability' on 'RemotePlayback': The callback provided as parameter 1 is not a function."));
        if (rpOff(s)) return Promise.reject(pDE('InvalidStateError', 'disableRemotePlayback attribute is present.'));
        var id = ++s.nextId, cb = a[0];
        s.cbs[id] = cb;
        return Promise.resolve(id).then(function (v) {
            global.setTimeout(function () { if (s.cbs[id] === cb) { try { cb.call(undefined, false); } catch (e) { if (global.reportError) global.reportError(e); } } }, 0);
            return v;
        });
    },
    cancelWatchAvailability: function (self, a, s) {
        if (rpOff(s)) return Promise.reject(pDE('InvalidStateError', 'disableRemotePlayback attribute is present.'));
        if (a[0] === undefined) { s.cbs = {}; return Promise.resolve(); }
        var id = Number(a[0]) | 0;
        if (!s.cbs[id]) return Promise.reject(pDE('NotFoundError', 'No callback with the given id.'));
        delete s.cbs[id];
        return Promise.resolve();
    },
    prompt: function (self, a, s) {
        var d = s.el && s.el.ownerDocument;
        if (!d || !d.defaultView) return Promise.reject(pDE('InvalidAccessError', 'The document is not fully active.'));
        if (rpOff(s)) return Promise.reject(pDE('InvalidStateError', 'disableRemotePlayback attribute is present.'));
        if (!(typeof global.__cyberTransientActivation === 'function' && global.__cyberTransientActivation()))
            return Promise.reject(pDE('InvalidAccessError', 'RemotePlayback::prompt() requires user gesture.'));
        return Promise.reject(pDE('NotFoundError', 'No remote playback devices found.'));
    }
};
/* (Digital Credentials: navigator.credentials.get/create with a digital member, checked as the spec has it, then
 * answered by the virtual wallet testdriver sets (__cyberWallet: respond, decline, wait); with none, the user never
 * picks one: pending till aborted) */
var DC_GET = ['openid4vp-v1-unsigned', 'openid4vp-v1-signed', 'openid4vp-v1-multisigned', 'org-iso-mdoc'];
var DC_CREATE = ['openid4vci'];
var dcPending = false;
var dcTE = function (m) { return new TypeError(m); };
var makeDC = null;
var dcFlow = function (what, a, feature, protos) {
    var kind = what === 'get' ? 'Request' : 'Creation';
    var fx = "Failed to execute '" + what + "' on 'CredentialsContainer': ";
    var o = a[0];
    if (o === undefined || o === null) o = {};
    if (typeof o !== 'object') return Promise.reject(dcTE(fx + "The provided value is not of type 'Credential" + kind + "Options'."));
    var doc = global.document;
    if (!doc || !doc.defaultView || global[Symbol.for('cyber.inactive')]) return Promise.reject(pDE('InvalidStateError', 'The document is not fully active.'));
    var signal = o.signal;
    if (signal !== undefined && signal !== null && signal.aborted) return Promise.reject(signal.reason);
    if (o.digital === undefined) return Promise.reject(pDE('NotSupportedError', "'" + what + "' is not supported."));
    if (typeof global.__cyberPermissionsPolicyAllows === 'function' && !global.__cyberPermissionsPolicyAllows(feature))
        return Promise.reject(pDE('NotAllowedError', "The '" + feature + "' feature is not enabled in this document."));
    /* (an opaque origin: SecurityError) */
    if (global.origin === 'null') return Promise.reject(pDE('SecurityError', 'An opaque origin cannot use the Digital Credentials API.'));
    var d = o.digital;
    if (d === null || typeof d !== 'object') return Promise.reject(dcTE(fx + "Failed to read the 'digital' property."));
    var reqs = d.requests;
    if (reqs === undefined) return Promise.reject(dcTE(fx + "Failed to read the 'requests' property from 'DigitalCredential" + kind + "Options': Required member is undefined."));
    try { reqs = Array.from(reqs); } catch (e) { return Promise.reject(dcTE(fx + 'The provided value cannot be converted to a sequence.')); }
    var list = [];
    for (var i = 0; i < reqs.length; i++) {
        var r = reqs[i];
        if (r === null || typeof r !== 'object' || r.protocol === undefined) return Promise.reject(dcTE(fx + "Failed to read the 'protocol' property: Required member is undefined."));
        var data = r.data;
        if (data === null || (typeof data !== 'object' && typeof data !== 'function')) return Promise.reject(dcTE(fx + "Failed to read the 'data' property: The provided value is not of type 'object'."));
        list.push({ protocol: String(r.protocol), data: data });
    }
    if (!list.length) return Promise.reject(dcTE(fx + 'At least one request must be given.'));
    var known = list.filter(function (x) { return protos.indexOf(x.protocol) >= 0; });
    if (!known.length) return Promise.reject(dcTE(fx + 'No requests with a supported protocol.'));
    if (!(typeof global.__cyberTransientActivation === 'function' && global.__cyberTransientActivation()))
        return Promise.reject(pDE('NotAllowedError', 'A user activation is required.'));
    /* (one already pending: rejected, as a task) */
    if (dcPending) return new Promise(function (res, rej) { global.setTimeout(function () { rej(pDE('NotAllowedError', 'A request is already pending.')); }, 0); });
    for (var k = 0; k < known.length; k++) {
        var js;
        try { js = JSON.stringify(known[k].data); } catch (e) { return Promise.reject(dcTE(fx + 'The request data could not be serialized.')); }
        if (js === undefined) return Promise.reject(dcTE(fx + 'The request data could not be serialized.'));
    }
    if (typeof global.__cyberConsumeActivation === 'function') global.__cyberConsumeActivation();
    dcPending = true;
    var wallet = null;
    try { wallet = global.__cyberWallet || (global.top && global.top.__cyberWallet) || null; } catch (e) { wallet = global.__cyberWallet || null; }
    return new Promise(function (res, rej) {
        var done = false;
        var finish = function (f, v) { if (done) return; done = true; dcPending = false; f(v); };
        if (signal) signal.addEventListener('abort', function () { finish(rej, signal.reason); });
        if (wallet && wallet.mode === 'respond') {
            var proto = wallet.protocol || known[0].protocol;
            var out = wallet.data === undefined ? {} : JSON.parse(JSON.stringify(wallet.data));
            global.setTimeout(function () { finish(res, makeDC ? makeDC(proto, out) : out); }, 0);
        } else if (wallet && wallet.mode === 'decline') global.setTimeout(function () { finish(rej, pDE('NotAllowedError', 'The user declined.')); }, 0);
        /* (the document going away: rejected, AbortError) */
        global.addEventListener('pagehide', function () { finish(rej, pDE('AbortError', 'The document is no longer fully active.')); });
    });
};
impl2.Credential = { static_isConditionalMediationAvailable: function () { return Promise.resolve(false); } };
impl2.CredentialsContainer = {
    get: function (self, a, s) { return dcFlow('get', a, 'digital-credentials-get', DC_GET); },
    create: function (self, a, s) { return dcFlow('create', a, 'digital-credentials-create', DC_CREATE); },
    preventSilentAccess: function (self, a, s) {
        var doc = global.document;
        if (!doc || !doc.defaultView || global[Symbol.for('cyber.inactive')]) return Promise.reject(pDE('InvalidStateError', 'The document is not fully active.'));
        return Promise.resolve(undefined);
    }
};
/* (the Async Clipboard: a clipboard of this browser's own, shared by the realms of a heap: what was written, read back;
 * the permissions and the permissions policy checked; clipboardchange to each realm's navigator.clipboard) */
var CBS = (function () {
    var SH = global.__cyberShared && typeof global.__cyberShared === 'object' ? global.__cyberShared : {};
    return SH.clipboard || (SH.clipboard = { items: {}, types: [], gen: 0, targets: [] });
})();
var cbDenied = function (feature, perm) {
    if (typeof global.__cyberPermissionsPolicyAllows === 'function' && !global.__cyberPermissionsPolicyAllows(feature)) return true;
    var st = typeof global.__cyberPermissionGet === 'function' ? global.__cyberPermissionGet(perm) : 'granted';
    return st === 'denied';
};
/* (a Blob of a clipboard type: a "web " custom format is no MIME type, so its type is kept as it is, lowercased) */
var cbBlob = function (parts, t) {
    t = String(t);
    var b = new global.Blob(parts, { type: t });
    if (t.slice(0, 4) === 'web ' && b.type !== t.toLowerCase() && global.__cyberMakeBlob && global.__cyberBlobBytes) {
        var by = global.__cyberBlobBytes(b);
        if (by) return global.__cyberMakeBlob(by, /[^\x20-\x7e]/.test(t) ? '' : t.toLowerCase());
    }
    return b;
};
var cbInactive = function () {
    var d = global.document;
    return !d || !d.defaultView || !!global[Symbol.for('cyber.inactive')];
};
var cbChanged = function () {
    CBS.gen++;
    var types = CBS.types.slice(), id = CBS.gen;
    CBS.targets.slice().forEach(function (t) {
        try {
            var C = t.realm.ClipboardChangeEvent;
            var ev = typeof C === 'function' ? new C('clipboardchange', { types: types, changeId: id }) : new t.realm.Event('clipboardchange');
            t.realm.setTimeout(function () { try { t.obj.dispatchEvent(ev); } catch (e) { } }, 0);
        } catch (e) { }
    });
};
var cbBlobOf = function (type, v) {
    return Promise.resolve(v).then(function (x) {
        if (global.Blob && x instanceof global.Blob) return x;
        /* (a string: only a text type's) */
        if (typeof x === 'string' && (type.slice(0, 5) === 'text/' || type.slice(0, 4) === 'web ')) return cbBlob([x], type);
        throw new TypeError("Failed to execute 'write' on 'Clipboard': The value for '" + type + "' is not a Blob.");
    });
};
var cbSanitize = function (html) {
    try {
        var d = new global.DOMParser().parseFromString(String(html), 'text/html');
        Array.prototype.slice.call(d.querySelectorAll('script')).forEach(function (n) { n.remove(); });
        Array.prototype.slice.call(d.querySelectorAll('*')).forEach(function (el) {
            Array.prototype.slice.call(el.attributes).forEach(function (at) { if (/^on/i.test(at.name)) el.removeAttribute(at.name); });
        });
        return d.body ? d.body.innerHTML : String(html);
    } catch (e) { return String(html); }
};
impl2.Clipboard = {
    write: function (self, a, s) {
        var what = "Failed to execute 'write' on 'Clipboard': ";
        var list = a[0];
        if (list === null || typeof list !== 'object' || typeof list[Symbol.iterator] !== 'function' || (global.Blob && list instanceof global.Blob))
            return Promise.reject(new TypeError(what + "The provided value cannot be converted to a sequence."));
        list = Array.from(list);
        for (var i = 0; i < list.length; i++)
            if (!list[i] || Object.prototype.toString.call(list[i]) !== '[object ClipboardItem]' || typeof list[i].getType !== 'function') return Promise.reject(new TypeError(what + "The provided value is not of type 'ClipboardItem'."));
        if (cbInactive()) return Promise.reject(pDE('NotAllowedError', 'Document is not fully active.'));
        if (cbDenied('clipboard-write', 'clipboard-write')) return Promise.reject(pDE('NotAllowedError', 'Write permission denied.'));
        if (list.length > 1) return Promise.reject(pDE('NotAllowedError', 'Support for multiple ClipboardItems is not implemented.'));
        if (!list.length) { CBS.items = {}; CBS.types = []; cbChanged(); return Promise.resolve(undefined); }
        var st = CBS_SLOTS(list[0]);
        var types = st ? st.types.slice() : Array.from(list[0].types || []);
        var custom = types.filter(function (t) { return t.slice(0, 4) === 'web '; });
        if (custom.length > 100) return Promise.reject(pDE('NotAllowedError', 'Too many custom formats.'));
        for (var k = 0; k < types.length; k++)
            if (types[k].slice(0, 4) !== 'web ' && CB_SUPPORTED.indexOf(types[k]) < 0) return Promise.reject(pDE('NotAllowedError', "Type '" + types[k] + "' not supported for write."));
        return Promise.all(types.map(function (t) { return cbBlobOf(t, st ? st.items[t] : list[0].getType(t)); })).then(function (blobs) {
            /* (a web custom format's Blob: of its type, with or without the prefix; an image/png one: a PNG) */
            var checks = types.map(function (t, i) {
                var b = blobs[i];
                if (t.slice(0, 4) === 'web ' && b.type && b.type !== t && b.type !== t.slice(4)) return Promise.reject(pDE('NotAllowedError', "Failed to execute 'write' on 'Clipboard': The Blob's type doesn't match '" + t + "'."));
                if (t === 'image/png') return b.slice(0, 8).arrayBuffer().then(function (ab) { var u = new Uint8Array(ab); if (u.length < 8 || u[0] !== 0x89 || u[1] !== 0x50 || u[2] !== 0x4e || u[3] !== 0x47) throw pDE('DataError', "Failed to execute 'write' on 'Clipboard': Image decode failed."); });
                return null;
            });
            return Promise.all(checks).then(function () { return blobs; });
        }).then(function (blobs) {
            var items = {};
            types.forEach(function (t, i) { items[t] = blobs[i]; });
            CBS.items = items;
            CBS.types = types;
            cbChanged();
        });
    },
    writeText: function (self, a, s) {
        if (a.length < 1) return Promise.reject(new TypeError("Failed to execute 'writeText' on 'Clipboard': 1 argument required, but only 0 present."));
        if (cbInactive()) return Promise.reject(pDE('NotAllowedError', 'Document is not fully active.'));
        if (cbDenied('clipboard-write', 'clipboard-write')) return Promise.reject(pDE('NotAllowedError', 'Write permission denied.'));
        CBS.items = { 'text/plain': new global.Blob([String(a[0])], { type: 'text/plain' }) };
        CBS.types = ['text/plain'];
        cbChanged();
        return Promise.resolve(undefined);
    },
    read: function (self, a, s) {
        var o = a[0];
        if (o !== undefined && o !== null && typeof o !== 'object') return Promise.reject(new TypeError("Failed to execute 'read' on 'Clipboard': The provided value is not of type 'ClipboardUnsanitizedFormats'."));
        var uns = o && o.unsanitized !== undefined ? o.unsanitized : [];
        if (uns === null || typeof uns !== 'object' || typeof uns[Symbol.iterator] !== 'function') return Promise.reject(new TypeError("Failed to execute 'read' on 'Clipboard': The provided value cannot be converted to a sequence."));
        uns = Array.from(uns).map(String);
        if (uns.length > 1 || uns.some(function (u) { return u !== 'text/html'; })) return Promise.reject(pDE('NotAllowedError', 'Unsanitized read is only supported for text/html.'));
        if (cbInactive()) return Promise.reject(pDE('NotAllowedError', 'Document is not fully active.'));
        if (cbDenied('clipboard-read', 'clipboard-read')) return Promise.reject(pDE('NotAllowedError', 'Read permission denied.'));
        var gen = CBS.gen, types = CBS.types.slice(), src = CBS.items;
        if (!types.length) return Promise.resolve([]);
        var items = {};
        types.forEach(function (t) {
            var b = src[t];
            if (t === 'text/html' && uns.indexOf('text/html') < 0) items[t] = b.text().then(function (h) { return new global.Blob([cbSanitize(h)], { type: 'text/html' }); });
            else if (t.slice(0, 4) === 'web ') items[t] = Promise.resolve(cbBlob([b], t));
            else items[t] = Promise.resolve(b);
        });
        var item = R2.create('ClipboardItem', { items: items, types: Object.freeze(types), presentationStyle: 'unspecified', gen: gen, live: true });
        return Promise.resolve([item]);
    },
    readText: function (self, a, s) {
        if (cbInactive()) return Promise.reject(pDE('NotAllowedError', 'Document is not fully active.'));
        if (cbDenied('clipboard-read', 'clipboard-read')) return Promise.reject(pDE('NotAllowedError', 'Read permission denied.'));
        var b = CBS.items['text/plain'];
        return b ? b.text() : Promise.resolve('');
    }
};
/* (a ClipboardItem's slots, for write: R2's) */
var CBS_SLOTS = function (it) { try { return R2.slots(it); } catch (e) { return null; } };
/* (a read item: stale once the clipboard has changed since, getType InvalidStateError) */
(function () {
    var g0 = impl2.ClipboardItem.getType;
    impl2.ClipboardItem.getType = function (self, a, s) {
        if (s.live && s.gen !== CBS.gen) return Promise.reject(pDE('InvalidStateError', "Failed to execute 'getType' on 'ClipboardItem': The clipboard has changed."));
        return g0(self, a, s);
    };
})();
/* (Geolocation: the position testdriver's emulation sets (bidi set_geolocation_override: top.__cyberGeo), none of this
 * machine's; the permission and the permissions policy checked, callbacks as tasks) */
var GEO_ERR_MSG = { 1: 'User denied Geolocation', 2: 'Position unavailable', 3: 'Timeout expired' };
var geoWatchId = 0, geoWatches = {};
var geoState = function () { try { return global.top.__cyberGeo || global.__cyberGeo || null; } catch (e) { return global.__cyberGeo || null; } };
var geoCheckCb = function (what, a) {
    if (typeof a[0] !== 'function') throw new TypeError("Failed to execute '" + what + "' on 'Geolocation': The callback provided as parameter 1 is not a function.");
    if (a[1] !== undefined && a[1] !== null && typeof a[1] !== 'function') throw new TypeError("Failed to execute '" + what + "' on 'Geolocation': The callback provided as parameter 2 is not a function.");
    if (a[2] !== undefined && a[2] !== null && typeof a[2] !== 'object') throw new TypeError("Failed to execute '" + what + "' on 'Geolocation': The provided value is not of type 'PositionOptions'.");
};
var geoError = function (code) { return R2.create('GeolocationPositionError', { code: code, message: GEO_ERR_MSG[code] }); };
var geoPosition = function (c) {
    var speed = c.speed === undefined || c.speed === null ? null : Number(c.speed);
    var heading = c.heading === undefined || c.heading === null || speed === 0 ? null : Number(c.heading);
    var coords = R2.create('GeolocationCoordinates', {
        latitude: Number(c.latitude), longitude: Number(c.longitude), accuracy: c.accuracy === undefined ? 1 : Number(c.accuracy),
        altitude: c.altitude === undefined || c.altitude === null ? null : Number(c.altitude),
        altitudeAccuracy: c.altitudeAccuracy === undefined || c.altitudeAccuracy === null ? null : Number(c.altitudeAccuracy),
        heading: heading, speed: speed });
    return R2.create('GeolocationPosition', { coords: coords, timestamp: Date.now() });
};
/* (one acquisition: a position, else an error code) */
var geoAcquire = function () {
    if (!global.isSecureContext) return { err: 1 };
    if (typeof global.__cyberPermissionsPolicyAllows === 'function' && !global.__cyberPermissionsPolicyAllows('geolocation')) return { err: 1 };
    var ps = typeof global.__cyberPermissionGet === 'function' ? global.__cyberPermissionGet('geolocation') : 'prompt';
    if (ps === 'denied') return { err: 1 };
    var g = geoState();
    if (g && g.error) return { err: 2 };
    if (g && g.coordinates) return { pos: geoPosition(g.coordinates) };
    return { err: 2 };
};
var geoRun = function (success, error, once, id) {
    global.setTimeout(function () {
        if (!once && !geoWatches[id]) return;
        var r = geoAcquire();
        try {
            if (r.pos) success.call(undefined, r.pos);
            else if (error) error.call(undefined, geoError(r.err));
        } catch (e) { if (typeof global.reportError === 'function') global.reportError(e); }
    }, 0);
};
impl2.GeolocationCoordinates = {
    toJSON: function (self, a, s) { return { accuracy: s.accuracy, latitude: s.latitude, longitude: s.longitude, altitude: s.altitude, altitudeAccuracy: s.altitudeAccuracy, heading: s.heading, speed: s.speed }; }
};
impl2.GeolocationPosition = {
    toJSON: function (self, a, s) { return { coords: s.coords.toJSON(), timestamp: s.timestamp }; }
};
impl2.Geolocation = {
    getCurrentPosition: function (self, a, s) {
        geoCheckCb('getCurrentPosition', a);
        geoRun(a[0], a[1], true, 0);
    },
    watchPosition: function (self, a, s) {
        geoCheckCb('watchPosition', a);
        var id = ++geoWatchId;
        geoWatches[id] = true;
        geoRun(a[0], a[1], false, id);
        return id;
    },
    clearWatch: function (self, a, s) { delete geoWatches[Number(a[0]) | 0]; }
};
/* (Keyboard Lock and Keyboard Map: navigator.keyboard; a lock taken (none is held here), the US layout's map) */
var KB_US = (function () {
    var m = [];
    'abcdefghijklmnopqrstuvwxyz'.split('').forEach(function (c) { m.push(['Key' + c.toUpperCase(), c]); });
    '0123456789'.split('').forEach(function (c) { m.push(['Digit' + c, c]); });
    [['Backquote', '`'], ['Minus', '-'], ['Equal', '='], ['BracketLeft', '['], ['BracketRight', ']'], ['Backslash', '\\'], ['Semicolon', ';'],
     ['Quote', "'"], ['Comma', ','], ['Period', '.'], ['Slash', '/'], ['IntlBackslash', '\\']].forEach(function (p) { m.push(p); });
    return m;
})();
var kbPending = null;
impl2.Keyboard = {
    getLayoutMap: function (self, a, s) {
        if (typeof global.__cyberPermissionsPolicyAllows === 'function' && !global.__cyberPermissionsPolicyAllows('keyboard-map'))
            return Promise.reject(pDE('SecurityError', "Failed to execute 'getLayoutMap' on 'Keyboard': getLayoutMap() must be called from a top-level browsing context or allowed by the permission policy."));
        return Promise.resolve(R2.create('KeyboardLayoutMap', { map: new Map(KB_US) }));
    },
    lock: function (self, a, s) {
        var codes = a[0] === undefined ? [] : a[0];
        if (codes === null || typeof codes !== 'object' || typeof codes[Symbol.iterator] !== 'function')
            return Promise.reject(new TypeError("Failed to execute 'lock' on 'Keyboard': The provided value cannot be converted to a sequence."));
        codes = Array.from(codes).map(String);
        var top = true;
        try { top = global.top === global; } catch (e) { top = false; }
        if (!top) return Promise.reject(pDE('InvalidStateError', "Failed to execute 'lock' on 'Keyboard': lock() must be called from a top-level browsing context."));
        if (kbPending) { var old = kbPending; kbPending = null; old.reject(pDE('AbortError', "Failed to execute 'lock' on 'Keyboard': A subsequent request canceled this one.")); }
        return new Promise(function (res, rej) {
            var me = { reject: rej };
            kbPending = me;
            global.setTimeout(function () { if (kbPending === me) { kbPending = null; res(undefined); } }, 0);
        });
    },
    unlock: function (self, a, s) { }
};
impl2.KeyboardLayoutMap = {
    get_size: function (self, s) { return s.map.size; }
};
/* (Payment Request: the constructor's checks as the spec has them; show() a sheet that stays open (no payment handler
 * here answers) till abort() or its details promise fails; canMakePayment for the methods a page could have) */
var PAY_SUPPORTED = ['basic-card', 'https://apple.com/apple-pay'];
var payShowing = false;
var payTE = function (m) { return new TypeError("Failed to construct 'PaymentRequest': " + m); };
var payRE = function (m) { return new RangeError("Failed to construct 'PaymentRequest': " + m); };
var payPMI = function (id) {
    if (id.indexOf(':') >= 0) {
        var u;
        try { u = new global.URL(id); } catch (e) { throw payRE("'" + id + "' is not a valid payment method identifier."); }
        if (u.protocol !== 'https:' || u.username || u.password) throw payRE("'" + id + "' is not a valid payment method identifier.");
        return;
    }
    if (!/^[a-z0-9]+(-[a-z0-9]+)*$/.test(id)) throw payRE("'" + id + "' is not a valid payment method identifier.");
};
var payAmount = function (a, what, total, mk) {
    if (a === null || typeof a !== 'object') throw mk ? mk("Required member amount is undefined.") : payTE('Required member amount is undefined.');
    if (a.currency === undefined) throw payTE("Required member currency is undefined.");
    if (a.value === undefined) throw payTE("Required member value is undefined.");
    var cur = String(a.currency), val = String(a.value);
    if (!/^[A-Za-z]{3}$/.test(cur)) throw payRE("'" + cur + "' is not a valid ISO 4217 currency code.");
    if (!/^-?[0-9]+(\.[0-9]+)?$/.test(val)) throw payTE("'" + val + "' is not a valid amount format for " + what + '.');
    if (total && val.charAt(0) === '-') throw payTE("Total amount value should be non-negative.");
    return { currency: cur.toUpperCase(), value: val };
};
var payItem = function (it, what, total) {
    if (it === null || typeof it !== 'object') throw payTE("The provided value is not of type 'PaymentItem'.");
    if (it.label === undefined) throw payTE('Required member label is undefined.');
    return { label: String(it.label), amount: payAmount(it.amount, what, total), pending: !!it.pending };
};
/* (PaymentDetailsBase's members: display items, shipping options (the last selected one), modifiers) */
var payDetails = function (d, s, ship, init) {
    if (d === null || typeof d !== 'object') throw payTE("The provided value is not of type 'PaymentDetailsInit'.");
    var out = {};
    if (d.total !== undefined || init) {
        if (d.total === undefined) throw payTE('Required member total is undefined.');
        out.total = payItem(d.total, 'total', true);
    }
    if (d.displayItems !== undefined) out.displayItems = Array.from(d.displayItems).map(function (x) { return payItem(x, 'displayItems', false); });
    if (d.shippingOptions !== undefined) {
        var seen = {}, sel = null, opts = [];
        Array.from(d.shippingOptions).forEach(function (o) {
            if (o === null || typeof o !== 'object' || o.id === undefined || o.label === undefined) throw payTE("The provided value is not of type 'PaymentShippingOption'.");
            var id = String(o.id);
            if (seen[id]) throw payTE("Cannot have duplicate shipping option identifiers.");
            seen[id] = true;
            opts.push({ id: id, label: String(o.label), amount: payAmount(o.amount, 'shippingOptions', false), selected: !!o.selected });
            if (o.selected) sel = id;
        });
        out.shippingOptions = opts;
        if (ship) s.shippingOption = sel;
    }
    if (d.modifiers !== undefined) out.modifiers = Array.from(d.modifiers).map(function (m) {
        if (m === null || typeof m !== 'object' || m.supportedMethods === undefined) throw payTE("Required member supportedMethods is undefined.");
        payPMI(String(m.supportedMethods));
        if (m.total !== undefined) payItem(m.total, 'modifiers total', true);
        if (m.data !== undefined && m.data !== null && typeof m.data !== 'object') throw payTE("PaymentDetailsModifier.data can't be converted to an Object.");
        if (m.data !== undefined) JSON.stringify(m.data);
        return m;
    });
    return out;
};
var payUUID = function () {
    var h = '0123456789abcdef', u = '';
    for (var i = 0; i < 36; i++) u += i === 8 || i === 13 || i === 18 || i === 23 ? '-' : i === 14 ? '4' : i === 19 ? h[(Math.random() * 4 | 0) + 8] : h[Math.random() * 16 | 0];
    return u;
};
var payInactive = function () { var d = global.document; return !d || !d.defaultView || !!global[Symbol.for('cyber.inactive')]; };
/* (Secure Payment Confirmation's "steps to validate payment method data": its credential ids, challenge, instrument,
 * rpId, payee and logos) */
var spcValidate = function (d) {
    var TE = function (m) { return new TypeError("Failed to construct 'PaymentRequest': " + m); };
    var RE = function (m) { return new RangeError("Failed to construct 'PaymentRequest': " + m); };
    if (d === null || d === undefined || typeof d !== 'object') throw TE('The secure-payment-confirmation data is missing.');
    var len = function (v) { return v instanceof ArrayBuffer ? v.byteLength : ArrayBuffer.isView(v) ? v.byteLength : -1; };
    var MAX = 1024 * 1024 - 1;
    var ids = d.credentialIds;
    if (!ids || typeof ids !== 'object' || typeof ids[Symbol.iterator] !== 'function') throw TE('credentialIds is required.');
    ids = Array.from(ids);
    if (!ids.length) throw RE('credentialIds must not be empty.');
    ids.forEach(function (c) {
        var n = len(c);
        if (n < 0) throw TE('A credential id is not a BufferSource.');
        if (n === 0) throw RE('A credential id must not be empty.');
        if (n > MAX) throw TE('A credential id is too large.');
    });
    var ch = d.challenge, cn = ch === null || ch === undefined ? -1 : len(ch);
    if (cn <= 0) throw TE('The challenge must not be empty.');
    if (cn > MAX) throw TE('The challenge is too large.');
    var ins = d.instrument;
    if (!ins || typeof ins !== 'object') throw TE('The instrument is required.');
    if (!String(ins.displayName === undefined ? '' : ins.displayName)) throw TE('The instrument displayName must not be empty.');
    var icon = ins.icon === undefined ? '' : String(ins.icon);
    if (!icon) throw TE('The instrument icon must not be empty.');
    try { new global.URL(icon); } catch (e) { throw TE('The instrument icon is not a valid URL.'); }
    if (ins.details !== undefined && !String(ins.details)) throw TE('The instrument details must not be empty.');
    if (d.rpId === undefined || !/^[A-Za-z0-9.-]+$/.test(String(d.rpId))) throw TE('The rpId is not a valid domain.');
    var hasName = d.payeeName !== undefined, hasOrigin = d.payeeOrigin !== undefined;
    if (!hasName && !hasOrigin) throw TE('A payee name or origin is required.');
    if (hasName && !String(d.payeeName)) throw TE('The payee name must not be empty.');
    if (hasOrigin) {
        var po = String(d.payeeOrigin);
        if (!po) throw TE('The payee origin must not be empty.');
        var pu = null;
        try { pu = new global.URL(po); } catch (e) { pu = null; }
        if (!pu || pu.protocol !== 'https:') throw TE('The payee origin must be an HTTPS origin.');
    }
    if (d.paymentEntitiesLogos !== undefined && d.paymentEntitiesLogos !== null) {
        Array.from(d.paymentEntitiesLogos).forEach(function (lg) {
            var u = lg && lg.url !== undefined ? String(lg.url) : '';
            if (!u) throw TE('A logo url must not be empty.');
            try { new global.URL(u); } catch (e) { throw TE('A logo url is not a valid URL.'); }
            if (!(lg.label !== undefined && String(lg.label))) throw TE('A logo label must not be empty.');
        });
    }
};
impl2.PaymentRequest.construct = function (self, a, s) {
    if (typeof global.__cyberPermissionsPolicyAllows === 'function' && !global.__cyberPermissionsPolicyAllows('payment'))
        throw pDE('SecurityError', "Failed to construct 'PaymentRequest': Must be in a top-level browsing context or an iframe needs to specify allow=\"payment\" explicitly.");
    if (a.length < 2) throw payTE('2 arguments required, but only ' + a.length + ' present.');
    var md = a[0];
    if (md === null || typeof md !== 'object' || typeof md[Symbol.iterator] !== 'function') throw payTE('The provided value cannot be converted to a sequence.');
    md = Array.from(md);
    if (!md.length) throw payTE('At least one payment method is required.');
    s.methods = md.map(function (m) {
        if (m === null || typeof m !== 'object' || m.supportedMethods === undefined) throw payTE('Required member supportedMethods is undefined.');
        var id = String(m.supportedMethods);
        payPMI(id);
        if (id === 'secure-payment-confirmation' && m.data !== undefined && m.data !== null) spcValidate(m.data);
        if (m.data !== undefined && m.data !== null && typeof m.data !== 'object') throw payTE("PaymentMethodData.data can't be converted to an Object.");
        if (m.data !== undefined && m.data !== null) JSON.stringify(m.data);
        return id;
    });
    var o = a[2];
    var ship = !!(o && typeof o === 'object' && o.requestShipping);
    s.shippingOption = null;
    s.details = payDetails(a[1], s, ship, true);
    s.id = a[1].id !== undefined ? String(a[1].id) : payUUID();
    s.shippingAddress = null;
    s.shippingType = ship ? (o.shippingType === undefined ? 'shipping' : String(o.shippingType)) : null;
    s.state = 'created';
};
impl2.PaymentRequest.get_id = function (self, s) { return s.id; };
impl2.PaymentRequest.get_shippingAddress = function (self, s) { return s.shippingAddress || null; };
impl2.PaymentRequest.get_shippingOption = function (self, s) { return s.shippingOption === undefined ? null : s.shippingOption; };
impl2.PaymentRequest.get_shippingType = function (self, s) { return s.shippingType === undefined ? null : s.shippingType; };
impl2.PaymentRequest.show = function (self, a, s) {
    if (payInactive()) { s.state = 'closed'; return Promise.reject(pDE('InvalidStateError', "Failed to execute 'show' on 'PaymentRequest': The document is not fully active.")); }
    var act = typeof global.__cyberTransientActivation === 'function' && global.__cyberTransientActivation();
    if (!act) return Promise.reject(pDE('SecurityError', "Failed to execute 'show' on 'PaymentRequest': PaymentRequest.show() requires transient user activation."));
    if (s.state !== 'created') return Promise.reject(pDE('InvalidStateError', "Failed to execute 'show' on 'PaymentRequest': Already called show() once."));
    if (typeof global.__cyberConsumeActivation === 'function') global.__cyberConsumeActivation();
    if (global.document && global.document.visibilityState === 'hidden') { s.state = 'closed'; return Promise.reject(pDE('AbortError', "Failed to execute 'show' on 'PaymentRequest': The document is hidden.")); }
    var top = global;
    try { top = global.top || global; void top.document; } catch (e) { top = global; }
    if (payShowing || top.__cyberPayShowing) { s.state = 'closed'; return Promise.reject(pDE('AbortError', "Failed to execute 'show' on 'PaymentRequest': Another PaymentRequest UI is already showing in a different tab or window.")); }
    if (!s.methods.some(function (m) { return PAY_SUPPORTED.indexOf(m) >= 0; })) { s.state = 'closed'; return Promise.reject(pDE('NotSupportedError', "Failed to execute 'show' on 'PaymentRequest': The payment method is not supported.")); }
    s.state = 'interactive';
    payShowing = true;
    try { top.__cyberPayShowing = true; } catch (e) { }
    var close = function () { payShowing = false; try { top.__cyberPayShowing = false; } catch (e) { } };
    return new Promise(function (res, rej) {
        s.abortShow = function (e) { if (s.state !== 'interactive') return; s.state = 'closed'; close(); rej(e); };
        var dp = a[0];
        if (dp !== undefined) Promise.resolve(dp).then(function (d) {
            try { payDetails(d, s, s.shippingType !== null, false); } catch (e) { s.abortShow(e); }
        }, function () { s.abortShow(pDE('AbortError', 'The details promise was rejected.')); });
    });
};
impl2.PaymentRequest.abort = function (self, a, s) {
    if (s.state !== 'interactive') return Promise.reject(pDE('InvalidStateError', "Failed to execute 'abort' on 'PaymentRequest': No show() request is pending."));
    s.abortShow(pDE('AbortError', 'The website has aborted the payment request.'));
    return Promise.resolve(undefined);
};
impl2.PaymentRequest.canMakePayment = function (self, a, s) {
    if (s.state !== 'created') return Promise.reject(pDE('InvalidStateError', "Failed to execute 'canMakePayment' on 'PaymentRequest': Cannot query payment request."));
    return Promise.resolve(s.methods.some(function (m) { return PAY_SUPPORTED.indexOf(m) >= 0; }));
};
impl2.PaymentRequest.hasEnrolledInstrument = function (self, a, s) {
    if (s.state !== 'created') return Promise.reject(pDE('InvalidStateError', "Failed to execute 'hasEnrolledInstrument' on 'PaymentRequest': Cannot query payment request."));
    return Promise.resolve(false);
};
impl2.PaymentRequestUpdateEvent = impl2.PaymentRequestUpdateEvent || {};
impl2.PaymentRequestUpdateEvent.updateWith = function (self, a, s) {
    if (!self.isTrusted) throw pDE('InvalidStateError', "Failed to execute 'updateWith' on 'PaymentRequestUpdateEvent': The event is not trusted.");
    if (s.waiting) throw pDE('InvalidStateError', "Failed to execute 'updateWith' on 'PaymentRequestUpdateEvent': updateWith() was already called.");
    s.waiting = true;
};
/* (Shape Detection: the image source checked (a broken image, a closed bitmap, a detached buffer: InvalidStateError); no
 * detector runs here, so nothing is found) */
var shapeDetect = function (what, a) {
    var src = a[0], DE = function (n, m) { return new global.DOMException("Failed to execute 'detect' on '" + what + "': " + m, n); };
    try {
        if (src === null || typeof src !== 'object') return Promise.reject(new TypeError("Failed to execute 'detect' on '" + what + "': The provided value is not of type 'ImageBitmapSource'."));
        if (global.ImageData && src instanceof global.ImageData) {
            var buf = src.data && src.data.buffer;
            if (!buf || buf.byteLength === 0 && src.width * src.height > 0) return Promise.reject(DE('InvalidStateError', 'The image data has been detached.'));
            return Promise.resolve([]);
        }
        if (global.ImageBitmap && src instanceof global.ImageBitmap) {
            if (src.width === 0 && src.height === 0) return Promise.reject(DE('InvalidStateError', 'The image bitmap has been closed.'));
            return Promise.resolve([]);
        }
        if (global.HTMLImageElement && src instanceof global.HTMLImageElement) {
            var isrc = src.currentSrc || src.getAttribute('src') || '';
            if (!isrc || (src.complete && src.naturalWidth === 0)) return Promise.reject(DE('InvalidStateError', 'The image element contains no image.'));
            /* (another origin's image, not CORS-checked: SecurityError) */
            try { var iu = new global.URL(isrc, global.document.baseURI); if (/^https?:$/.test(iu.protocol) && iu.origin !== global.location.origin && src.getAttribute('crossorigin') === null) return Promise.reject(DE('SecurityError', 'Source would taint origin.')); } catch (e) { }
            return Promise.resolve([]);
        }
        if (global.HTMLVideoElement && src instanceof global.HTMLVideoElement) {
            if (src.readyState === 0) return Promise.reject(DE('InvalidStateError', 'The video element has no data.'));
            return Promise.resolve([]);
        }
        if ((global.HTMLCanvasElement && src instanceof global.HTMLCanvasElement) || (global.OffscreenCanvas && src instanceof global.OffscreenCanvas)) return Promise.resolve([]);
        /* (a Blob, an SVG image, a VideoFrame: sources this detector does not take) */
        return Promise.reject(DE('NotSupportedError', 'The source type is not supported.'));
    } catch (e) { return Promise.reject(e); }
};
impl2.FaceDetector = { detect: function (self, a, s) { return shapeDetect('FaceDetector', a); } };
impl2.BarcodeDetector = { detect: function (self, a, s) { return shapeDetect('BarcodeDetector', a); }, static_getSupportedFormats: function () { return Promise.resolve([]); } };
/* ---- Web NFC: NDEFRecord and NDEFMessage, "convert NDEFRecordInit to NDEF record" and the message's records ---- */
var ndefCtx = null;   /* (a record made for a message's records: the record type it is embedded in, its depth) */
var ndefBytes = function (v) {
    if (v instanceof ArrayBuffer || (typeof SharedArrayBuffer === 'function' && v instanceof SharedArrayBuffer)) return new Uint8Array(v.slice(0));
    if (ArrayBuffer.isView(v)) return new Uint8Array(v.buffer, v.byteOffset, v.byteLength).slice();
    return null;
};
var ndefIsMessageInit = function (v) {
    return v !== null && typeof v === 'object' && !ndefBytes(v) && 'records' in v;
};
var ndefNameErr = function (m) { return new TypeError("Failed to construct 'NDEFRecord': " + m); };
var ndefRecords = function (msg, depth, ctxType) {
    if (depth > 32) throw ndefNameErr('The NDEF message is nested too deeply.');
    var recs = msg.records;
    if (recs === undefined || recs === null || typeof recs !== 'object' || typeof recs[Symbol.iterator] !== 'function') throw new TypeError('NDEFMessageInit#records must be a sequence.');
    var list = Array.from(recs);
    if (!list.length) throw new TypeError('NDEFMessageInit#records is empty.');
    return list.map(function (ri) {
        var was = ndefCtx;
        ndefCtx = { type: ctxType, depth: depth + 1 };
        try { return new global.NDEFRecord(ri); } finally { ndefCtx = was; }
    });
};
var ndefExternal = function (t) {
    if (/[^\x00-\x7f]/.test(t)) return 'The external type must be an ASCII string.';
    if (t.length > 255) return 'The external type should not be longer than 255.';
    var c = t.indexOf(':');
    if (c < 0) return 'The external type must have a \':\'.';
    var dom = t.slice(0, c), typ = t.slice(c + 1);
    if (!dom || !/^[A-Za-z0-9.-]+$/.test(dom)) return 'The domain should not be empty.';
    if (!typ || !/^[A-Za-z0-9()+,\-:=@;$_!*'.]+$/.test(typ)) return 'The type is not valid.';
    return null;
};
var ndefLocal = function (t) {
    if (/[^\x00-\x7f]/.test(t)) return 'The local type must be an ASCII string.';
    if (t.length - 1 > 255) return 'The local type excluding the prefix \':\' should not be longer than 255.';
    if (!/^:[a-z0-9]/.test(t)) return 'The local type must have a lower case letter or digit following the prefix \':\'.';
    return null;
};
var ndefImpl = {
    NDEFRecord: {
        construct: function (self, a, s) {
            if (a.length < 1) throw new TypeError("Failed to construct 'NDEFRecord': 1 argument required, but only 0 present.");
            var init = a[0], ctx = ndefCtx;
            ndefCtx = null;
            if (init === null || typeof init !== 'object') throw ndefNameErr('The provided value is not of type \'NDEFRecordInit\'.');
            if (init.recordType === undefined) throw ndefNameErr('recordType is a required field.');
            var rt = String(init.recordType), depth = ctx ? ctx.depth : 0;
            if (depth > 32) throw ndefNameErr('The NDEF message is nested too deeply.');
            var data = init.data;
            if (init.mediaType !== undefined && rt !== 'mime') throw ndefNameErr('mediaType does not apply for ' + rt + ' records.');
            s.recordType = rt; s.mediaType = null; s.id = init.id !== undefined ? String(init.id) : null;
            s.encoding = null; s.lang = null; s.bytes = null; s.records = null; s.embeds = false;
            if (rt === 'empty') {
                if (s.id !== null) throw ndefNameErr('id does not apply for empty records.');
                return;
            }
            if (rt === 'text') {
                var enc = init.encoding !== undefined ? String(init.encoding) : undefined;
                if (typeof data === 'string') {
                    if (enc !== undefined && enc !== 'utf-8') throw ndefNameErr('A string text record is encoded in utf-8.');
                    s.bytes = new global.TextEncoder().encode(data);
                    s.encoding = 'utf-8';
                } else {
                    var b = ndefBytes(data);
                    if (!b) throw ndefNameErr('The data of a text record is a string or a BufferSource.');
                    if (enc !== undefined && ['utf-8', 'utf-16', 'utf-16be', 'utf-16le'].indexOf(enc) < 0) throw ndefNameErr('The encoding is not supported.');
                    s.bytes = b;
                    s.encoding = enc === undefined ? 'utf-8' : enc;
                }
                var dl = '';
                try { dl = global.document && global.document.documentElement ? String(global.document.documentElement.lang || '') : ''; } catch (e) { }
                s.lang = init.lang !== undefined ? String(init.lang) : (dl || 'en');
                return;
            }
            if (rt === 'url' || rt === 'absolute-url') {
                if (typeof data !== 'string') throw ndefNameErr('The data of a url record is a string.');
                try { if (rt === 'absolute-url') new global.URL(data); else new global.URL(data, global.location && global.location.href); }
                catch (e) { throw ndefNameErr('The data is not a valid URL.'); }
                s.bytes = new global.TextEncoder().encode(data);
                return;
            }
            if (rt === 'mime' || rt === 'unknown') {
                var mb = ndefBytes(data);
                if (!mb) throw ndefNameErr('Only BufferSource is allowed to be the record data.');
                s.bytes = mb;
                if (rt === 'mime') s.mediaType = init.mediaType !== undefined ? String(init.mediaType) : 'application/octet-stream';
                return;
            }
            if (rt === 'smart-poster') {
                if (!ndefIsMessageInit(data)) throw ndefNameErr('The data of a smart-poster record is an NDEFMessageInit.');
                var recs = ndefRecords(data, depth, 'smart-poster');
                var count = function (f) { return recs.filter(f).length; };
                if (count(function (r) { return r.recordType === 'url' || r.recordType === 'absolute-url'; }) !== 1) throw ndefNameErr('A smart-poster record must contain one URI record.');
                [':t', ':s', ':act'].forEach(function (k) { if (count(function (r) { return r.recordType === k; }) > 1) throw ndefNameErr('A smart-poster record must not contain more than one ' + k + ' record.'); });
                recs.forEach(function (r) {
                    if (r.recordType === ':s' && (!r.data || r.data.byteLength !== 4)) throw ndefNameErr('A size record has a 4-byte payload.');
                    if (r.recordType === ':act' && (!r.data || r.data.byteLength !== 1)) throw ndefNameErr('An action record has a 1-byte payload.');
                });
                s.records = recs; s.embeds = true;
                return;
            }
            var bad = rt.charAt(0) === ':' ? (ctx ? ndefLocal(rt) : 'The local type record must be embedded in the payload of another record.') : ndefExternal(rt);
            if (bad) throw ndefNameErr(bad);
            s.embeds = true;
            var xb = ndefBytes(data);
            if (xb) { s.bytes = xb; return; }
            if (!ndefIsMessageInit(data)) throw ndefNameErr('Only BufferSource and NDEFMessageInit are allowed to be the record data.');
            s.records = ndefRecords(data, depth, rt);
        },
        get_recordType: function (self, s) { return s.recordType; },
        get_mediaType: function (self, s) { return s.mediaType; },
        get_id: function (self, s) { return s.id; },
        get_encoding: function (self, s) { return s.encoding; },
        get_lang: function (self, s) { return s.lang; },
        get_data: function (self, s) {
            if (!s.bytes) return null;
            if (!s.dv) s.dv = new DataView(s.bytes.buffer.slice(0));
            return s.dv;
        },
        toRecords: function (self, a, s) {
            if (!s.embeds) throw pDE('NotSupportedError', "Failed to execute 'toRecords' on 'NDEFRecord': Only smart-poster, external type and local type records could have embedded records.");
            return s.records ? s.records.slice() : null;
        }
    },
    NDEFMessage: {
        construct: function (self, a, s) {
            if (a.length < 1) throw new TypeError("Failed to construct 'NDEFMessage': 1 argument required, but only 0 present.");
            var m = a[0];
            if (m === null || typeof m !== 'object') throw new TypeError("Failed to construct 'NDEFMessage': The provided value is not of type 'NDEFMessageInit'.");
            s.records = ndefRecords(m, 0, null);
        },
        get_records: function (self, s) {
            if (!s.frozen) s.frozen = Object.freeze(s.records.slice());
            return s.frozen;
        }
    }
};
ndefImpl.NDEFReadingEvent = {
    construct: function (self, a, s) {
        var init = a[1];
        if (init === null || typeof init !== 'object' || init.message === undefined) throw new TypeError("Failed to construct 'NDEFReadingEvent': required member message is undefined.");
        s.serialNumber = init.serialNumber === undefined || init.serialNumber === null ? '' : String(init.serialNumber);
        s.message = new global.NDEFMessage(init.message);
    },
    get_serialNumber: function (self, s) { return s.serialNumber; },
    get_message: function (self, s) { return s.message; }
};
Object.keys(ndefImpl).forEach(function (k) { impl2[k] = ndefImpl[k]; });

R2 = __cyberIdlInstall(global, impl2);
/* (hasEnrolledInstrument, a tentative operation the IDL file lacks) */
if (R2.made.PaymentRequest && !R2.made.PaymentRequest.prototype.hasEnrolledInstrument) Object.defineProperty(R2.made.PaymentRequest.prototype, "hasEnrolledInstrument", { writable: true, enumerable: true, configurable: true, value: function hasEnrolledInstrument() { if (!R2.has(this)) return Promise.reject(new TypeError("Illegal invocation")); return impl2.PaymentRequest.hasEnrolledInstrument(this, [], R2.slots(this)); } });
/* (KeyboardLayoutMap: a readonly maplike of its map) */
if (R2.made.KeyboardLayoutMap) (function () {
    var KP = R2.made.KeyboardLayoutMap.prototype;
    var mp = function (o) { var s = R2.has(o) ? R2.slots(o) : null; if (!s || !s.map) throw new TypeError("Illegal invocation"); return s.map; };
    var put = function (n, len, f) { Object.defineProperty(f, "name", { value: n }); Object.defineProperty(f, "length", { value: len }); Object.defineProperty(KP, n, { value: f, writable: true, enumerable: true, configurable: true }); };
    put("entries", 0, function () { return mp(this).entries(); });
    put("keys", 0, function () { return mp(this).keys(); });
    put("values", 0, function () { return mp(this).values(); });
    put("get", 1, function (k) { var m = mp(this), v = m.get(String(k)); return v === undefined ? undefined : v; });
    put("has", 1, function (k) { return mp(this).has(String(k)); });
    put("forEach", 1, function (cb, t) { var self = this; if (typeof cb !== "function") throw new TypeError("The callback provided as parameter 1 is not a function."); mp(this).forEach(function (v, k) { cb.call(t, v, k, self); }); });
    Object.defineProperty(KP, Symbol.iterator, { value: KP.entries, writable: true, configurable: true });
    if (!Object.getOwnPropertyDescriptor(KP, "size")) Object.defineProperty(KP, "size", { get: Object.defineProperty(function () { return mp(this).size; }, "name", { value: "get size" }), enumerable: true, configurable: true });
})();
/* (DigitalCredential: a Credential, type "digital", its protocol and data) */
if (R2.made.Credential && win) (function () {
    var Cr = R2.made.Credential, DCS = new WeakMap();
    var DC = function DigitalCredential() { throw dcTE('Illegal constructor'); };
    DC.prototype = Object.create(Cr.prototype, { constructor: { value: DC, writable: true, configurable: true } });
    Object.setPrototypeOf(DC, Cr);
    ['protocol', 'data'].forEach(function (k) {
        var g = { [k]: function () { var v = DCS.get(this); if (!v) throw dcTE('Illegal invocation'); return v[k]; } }[k];
        Object.defineProperty(g, 'name', { value: 'get ' + k });
        Object.defineProperty(DC.prototype, k, { get: g, enumerable: true, configurable: true });
    });
    var ua = { userAgentAllowsProtocol: function (p) {
        if (arguments.length < 1) throw dcTE("Failed to execute 'userAgentAllowsProtocol' on 'DigitalCredential': 1 argument required, but only 0 present.");
        return DC_GET.indexOf(String(p)) >= 0 || DC_CREATE.indexOf(String(p)) >= 0;
    } }.userAgentAllowsProtocol;
    Object.defineProperty(DC, 'userAgentAllowsProtocol', { value: ua, writable: true, enumerable: true, configurable: true });
    Object.defineProperty(DC.prototype, Symbol.toStringTag, { value: 'DigitalCredential', configurable: true });
    Object.defineProperty(DC.prototype, 'toJSON', { value: function toJSON() { var v = DCS.get(this); if (!v) throw dcTE('Illegal invocation'); return { id: '', type: 'digital', protocol: v.protocol, data: v.data }; }, writable: true, enumerable: true, configurable: true });
    Object.defineProperty(global, 'DigitalCredential', { value: DC, writable: true, configurable: true });
    if (global.__cyberSecureOnly) global.__cyberSecureOnly.push('DigitalCredential');
    makeDC = function (protocol, data) {
        var o = R2.create('Credential', { id: '', type: 'digital' });
        Object.setPrototypeOf(o, DC.prototype);
        DCS.set(o, { protocol: protocol, data: data });
        return o;
    };
})();
if (R2.made.RemotePlayback) Object.defineProperty(global, '__cyberRemoteOf', { configurable: true, value: function (el) {
    if (!el.__cyberRemote) Object.defineProperty(el, '__cyberRemote', { value: R2.create('RemotePlayback', { el: el, cbs: {}, nextId: 0, state: 'disconnected' }), configurable: true });
    return el.__cyberRemote;
} });
/* (navigator.presentation and navigator.credentials: a window's, [SameObject], [SecureContext]; no displays or credentials here) */
[['presentation', 'Presentation'], ['credentials', 'CredentialsContainer'], ['wakeLock', 'WakeLock'], ['clipboard', 'Clipboard'], ['geolocation', 'Geolocation'], ['keyboard', 'Keyboard']].forEach(function (p) {
    var C = R2.made[p[1]], NP = global.Navigator && global.Navigator.prototype;
    if (!C || !NP || !win || Object.prototype.hasOwnProperty.call(NP, p[0])) return;
    var obj = null;
    var get = function () { if (!(this instanceof global.Navigator)) throw TE('Illegal invocation'); if (!obj) { obj = R2.create(p[1], {}); if (p[1] === 'Clipboard') CBS.targets.push({ realm: global, obj: obj }); } return obj; };
    Object.defineProperty(get, 'name', { value: 'get ' + p[0] });
    Object.defineProperty(NP, p[0], { get: get, enumerable: true, configurable: true });
    if (global.__cyberSecureOnly && p[0] !== 'geolocation') global.__cyberSecureOnly.push([NP, p[0]]);
});
/* (navigator.serial: no devices here, the interface's object for pages to find) */
if (R2.made.Serial) (function () {
    var N = global.WorkerNavigator && typeof global.WorkerGlobalScope === 'function' && global instanceof global.WorkerGlobalScope ? global.WorkerNavigator : global.Navigator;
    var NP = N && N.prototype;
    if (!NP || Object.prototype.hasOwnProperty.call(NP, 'serial')) return;
    if (N !== global.Navigator && (global.__cyberWorkerInsecure || (typeof global.ServiceWorkerGlobalScope === 'function' && global instanceof global.ServiceWorkerGlobalScope) ||
        (typeof global.SharedWorkerGlobalScope === 'function' && global instanceof global.SharedWorkerGlobalScope))) return;
    var obj = null;
    var get = function () { if (!obj) obj = R2.create('Serial', {}); return obj; };
    Object.defineProperty(get, 'name', { value: 'get serial' });
    Object.defineProperty(NP, 'serial', { get: get, enumerable: true, configurable: true });
    if (global.__cyberSecureOnly && N === global.Navigator) global.__cyberSecureOnly.push([NP, 'serial']);
})();

Object.defineProperty(global, '__cyberPressure', { configurable: true, value: {
    create: function (type, meta) {
        type = String(type);
        if (PR.sources[type]) throw new Error('A virtual pressure source for "' + type + '" already exists');
        PR.sources[type] = { supported: !(meta && meta.supported === false) };
    },
    update: function (type, sample, est) {
        type = String(type);
        if (!PR.sources[type]) throw new Error('No virtual pressure source for "' + type + '"');
        if (P_STATES.indexOf(String(sample)) < 0) throw new Error('bad pressure state');
        var est_ = est === undefined || est === null ? null : Number(est);
        PR.sources[type].last = { state: String(sample), est: est_ };
        pDeliver(type, String(sample), est_);
    },
    remove: function (type) { delete PR.sources[String(type)]; }
} });
