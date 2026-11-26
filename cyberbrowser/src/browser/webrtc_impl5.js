/* ---- MediaStream Image Capture (W3C mediacapture-image): a video track's image capture controls (white balance,
 * exposure, focus, PTZ, torch...) and the photo state ImageCapture reads (idl_apis3_impl.js), over the realm's image
 * capture service.  There is no camera behind it: the service is the ImageCaptureTest interface's mock, with the
 * semantics of the Chromium polyfill (resources/chromium/mock-imagecapture.js): its state in the mojom form, enums as
 * numbers.  Without the mock, a track has none of these controls. ---- */
var IC = { mock: null, inited: false };
var IC_MM = ['none', 'manual', 'single-shot', 'continuous'], IC_FL = ['off', 'auto', 'flash'], IC_RE = ['never', 'always', 'controllable'];
var IC_MODES = { whiteBalanceMode: ['supportedWhiteBalanceModes', 'currentWhiteBalanceMode', 'WhiteBalanceMode'],
                 exposureMode: ['supportedExposureModes', 'currentExposureMode', 'ExposureMode'],
                 focusMode: ['supportedFocusModes', 'currentFocusMode', 'FocusMode'] };
var IC_RANGES = ['exposureCompensation', 'exposureTime', 'colorTemperature', 'iso', 'brightness', 'contrast', 'saturation', 'sharpness',
                 'focusDistance', 'pan', 'tilt', 'zoom'];
var IC_PTZ = ['pan', 'tilt', 'zoom'];
var IC_KEYS = Object.keys(IC_MODES).concat(IC_RANGES, ['pointsOfInterest', 'torch']);
function icDefaultState() {
    var r = function (min, max, cur, step) { return { min: min, max: max, current: cur, step: step }; };
    return {
        supportedWhiteBalanceModes: [2, 3], currentWhiteBalanceMode: 3,
        supportedExposureModes: [1, 2, 3], currentExposureMode: 1,
        supportedFocusModes: [1, 2], currentFocusMode: 1,
        pointsOfInterest: [{ x: 0.4, y: 0.6 }],
        exposureCompensation: r(-200, 200, 33, 33), exposureTime: r(100, 100000, 1000, 100), colorTemperature: r(2500, 6500, 6000, 1000),
        iso: r(100, 12000, 400, 1), brightness: r(1, 10, 5, 1), contrast: r(2, 9, 5, 1), saturation: r(3, 8, 6, 1), sharpness: r(4, 7, 7, 1),
        focusDistance: r(1, 10, 3, 1), pan: r(0, 10, 5, 2), tilt: r(0, 10, 5, 2), zoom: r(0, 10, 5, 5),
        supportsTorch: true, torch: false, redEyeReduction: 2,
        height: r(240, 2448, 240, 2), width: r(320, 3264, 320, 3), fillLightMode: [1, 2],
        supportedBackgroundBlurModes: [0, 1], backgroundBlurMode: 0,
        supportedFaceFramingModes: [], supportedEyeGazeCorrectionModes: [], supportedBackgroundSegmentationMaskStates: []
    };
}
function IcMock() { this.state_ = { state: icDefaultState() }; this.settings_ = null; }
IcMock.prototype = {
    state: function () { return this.state_.state; },
    options: function () { return this.settings_; },
    reset: function () { },
    turnOffBackgroundBlurMode: function () { this.state_.state.backgroundBlurMode = 0; },
    turnOnBackgroundBlurMode: function () { this.state_.state.backgroundBlurMode = 1; },
    turnOffSupportedBackgroundBlurModes: function () { this.state_.state.supportedBackgroundBlurModes = [0]; },
    turnOnSupportedBackgroundBlurModes: function () { this.state_.state.supportedBackgroundBlurModes = [1]; },
    /* (the polyfill's setPhotoOptions: the settings kept, the state's current values set from them) */
    setPhotoOptions: function (st) {
        var s = this.state_.state;
        this.settings_ = st;
        if (st.hasIso) s.iso.current = st.iso;
        if (st.hasHeight) s.height.current = st.height;
        if (st.hasWidth) s.width.current = st.width;
        if (st.hasPan) s.pan.current = st.pan;
        if (st.hasTilt) s.tilt.current = st.tilt;
        if (st.hasZoom) s.zoom.current = st.zoom;
        if (st.hasFocusMode) s.currentFocusMode = st.focusMode;
        if (st.hasFocusDistance) s.focusDistance.current = st.focusDistance;
        if (st.pointsOfInterest.length > 0) s.pointsOfInterest = st.pointsOfInterest;
        if (st.hasExposureMode) s.currentExposureMode = st.exposureMode;
        if (st.hasExposureCompensation) s.exposureCompensation.current = st.exposureCompensation;
        if (st.hasExposureTime) s.exposureTime.current = st.exposureTime;
        if (st.hasWhiteBalanceMode) s.currentWhiteBalanceMode = st.whiteBalanceMode;
        if (st.hasFillLightMode) s.fillLightMode = [st.fillLightMode];
        if (st.hasRedEyeReduction) s.redEyeReduction = st.redEyeReduction;
        if (st.hasColorTemperature) s.colorTemperature.current = st.colorTemperature;
        if (st.hasBrightness) s.brightness.current = st.brightness;
        if (st.hasContrast) s.contrast.current = st.contrast;
        if (st.hasSaturation) s.saturation.current = st.saturation;
        if (st.hasSharpness) s.sharpness.current = st.sharpness;
        if (st.hasTorch) s.torch = st.torch;
        return true;
    },
    takePhoto: function () { return { mimeType: 'image/cat', data: new Array(2) }; }
};
/* (the options a set of constraints or photo settings makes, the mojom form: hasX and X) */
function icNewOptions() {
    var o = { pointsOfInterest: [] };
    IC_RANGES.concat(['WhiteBalanceMode', 'ExposureMode', 'FocusMode', 'Torch', 'Height', 'Width', 'RedEyeReduction', 'FillLightMode', 'BackgroundBlurMode']).forEach(function (k) {
        o['has' + k.charAt(0).toUpperCase() + k.slice(1)] = false;
    });
    return o;
}
function icPtzAllowed() {
    var g = global.__cyberPermissionGet;
    return typeof g === 'function' && g('camera-ptz') === 'granted';
}
function icOn(s) { return !!IC.mock && s.kind === 'video' && !s.remote && s.readyState !== 'ended'; }
function icCaps(st) {
    var c = {};
    Object.keys(IC_MODES).forEach(function (k) { c[k] = st[IC_MODES[k][0]].map(function (i) { return IC_MM[i]; }); });
    IC_RANGES.forEach(function (k) {
        if (IC_PTZ.indexOf(k) >= 0 && !icPtzAllowed()) return;
        var r = st[k];
        if (r && r.max !== undefined) c[k] = { min: r.min, max: r.max, step: r.step };
    });
    c.torch = !!st.supportsTorch;
    return c;
}
function icSettings(st) {
    var o = {};
    Object.keys(IC_MODES).forEach(function (k) { o[k] = IC_MM[st[IC_MODES[k][1]]]; });
    o.pointsOfInterest = (st.pointsOfInterest || []).map(function (p) { return { x: p.x, y: p.y }; });
    IC_RANGES.forEach(function (k) {
        if (IC_PTZ.indexOf(k) >= 0 && !icPtzAllowed()) return;
        var r = st[k];
        if (r && r.current !== undefined) o[k] = r.current;
    });
    o.torch = !!st.torch;
    return o;
}
/* (one constraint's value: may the device take it?  a mode one of its modes, a number in its range, torch only with a
 * torch, PTZ only with the permission) */
function icFits(st, k, v) {
    if (IC_MODES[k]) return st[IC_MODES[k][0]].indexOf(IC_MM.indexOf(String(v))) >= 0;
    if (k === 'torch') return !v || !!st.supportsTorch;
    if (k === 'pointsOfInterest') return Array.isArray(v);
    if (IC_PTZ.indexOf(k) >= 0 && !icPtzAllowed()) return false;
    var r = st[k], n = Number(v);
    return !!r && r.max !== undefined && isFinite(n) && n >= r.min && n <= r.max;
}
function icValueOf(v) {
    if (isObj(v) && !Array.isArray(v)) return v.exact !== undefined ? v.exact : v.ideal !== undefined ? v.ideal : undefined;
    return v;
}
/* (constraints taken by the device: their options, or the name of a required one it can't meet) */
function icOptions(st, c) {
    var opts = icNewOptions(), bad = null;
    var take = function (set, required) {
        IC_KEYS.forEach(function (k) {
            if (bad || !(k in set)) return;
            var raw = set[k];
            if (required && isObj(raw) && !Array.isArray(raw)) {
                var lo = raw.min !== undefined ? Number(raw.min) : null, hi = raw.max !== undefined ? Number(raw.max) : null;
                if (raw.exact !== undefined && !icFits(st, k, raw.exact)) { bad = k; return; }
                if (lo !== null && st[k] && st[k].max !== undefined && lo > st[k].max) { bad = k; return; }
                if (hi !== null && st[k] && st[k].min !== undefined && hi < st[k].min) { bad = k; return; }
            }
            var v = icValueOf(raw);
            if (v === undefined || !icFits(st, k, v)) return;
            if (k === 'pointsOfInterest') { opts.pointsOfInterest = v.map(function (p) { return { x: Number(p.x), y: Number(p.y) }; }); return; }
            var hk = 'has' + (IC_MODES[k] ? IC_MODES[k][2] : k.charAt(0).toUpperCase() + k.slice(1));
            opts[hk] = true;
            opts[IC_MODES[k] ? k : k] = IC_MODES[k] ? IC_MM.indexOf(String(v)) : k === 'torch' ? !!v : Number(v);
        });
    };
    take(c, true);
    if (Array.isArray(c.advanced)) c.advanced.forEach(function (a) { if (isObj(a)) take(a, false); });
    return { opts: opts, bad: bad };
}
function icStrip(c) {
    var o = {};
    Object.keys(c).forEach(function (k) {
        if (IC_KEYS.indexOf(k) >= 0) return;
        if (k === 'advanced' && Array.isArray(c.advanced)) {
            o.advanced = c.advanced.map(function (a) { var b = {}; if (isObj(a)) Object.keys(a).forEach(function (x) { if (IC_KEYS.indexOf(x) < 0) b[x] = a[x]; }); return b; });
            return;
        }
        o[k] = c[k];
    });
    return o;
}
(function () {
    var T = impl.MediaStreamTrack;
    var caps0 = T.getCapabilities, set0 = T.getSettings, apply0 = T.applyConstraints;
    T.getCapabilities = function (self, a, s) {
        var c = caps0(self, a, s);
        if (icOn(s)) { var x = icCaps(IC.mock.state()); Object.keys(x).forEach(function (k) { c[k] = x[k]; }); }
        return c;
    };
    T.getSettings = function (self, a, s) {
        var c = set0(self, a, s);
        if (icOn(s)) { var x = icSettings(IC.mock.state()); Object.keys(x).forEach(function (k) { c[k] = x[k]; }); }
        return c;
    };
    T.applyConstraints = function (self, a, s) {
        var c = a[0] === undefined ? {} : a[0];
        if (!icOn(s) || !isObj(c)) return apply0(self, a, s);
        var st = IC.mock.state(), r = icOptions(st, c);
        if (r.bad) return Promise.reject(new global.OverconstrainedError(r.bad, 'Cannot satisfy constraints'));
        var p = apply0(self, [icStrip(c)], s);
        s.constraints = JSON.parse(JSON.stringify(c));
        IC.mock.setPhotoOptions(r.opts);
        return p;
    };
})();
/* (what idl_apis3_impl.js's ImageCapture asks: the service's state for a track, its photo options set, a photo) */
Object.defineProperty(global, '__cyberImageCapture', { configurable: true, value: {
    state: function () { return IC.mock ? IC.mock.state() : null; },
    setOptions: function (o) { if (IC.mock) IC.mock.setPhotoOptions(o); },
    photo: function () { return IC.mock ? IC.mock.takePhoto() : null; },
    newOptions: icNewOptions, MM: IC_MM, FL: IC_FL, RE: IC_RE
} });
/* (the test interface, ImageCaptureTest, the polyfill's ImageCaptureTestChromium) */
(function () {
    if (typeof global.importScripts === 'function') return;
    var ImageCaptureTest = function ImageCaptureTest() {
        if (!new.target) throw new TypeError("Class constructor ImageCaptureTest cannot be invoked without 'new'");
        Object.freeze(this);
    };
    ImageCaptureTest.prototype.initialize = function () {
        if (IC.inited) throw new Error('Call reset() before initialize().');
        IC.mock = new IcMock();
        IC.inited = true;
    };
    ImageCaptureTest.prototype.reset = function () {
        if (!IC.inited) return Promise.reject(new Error('Call initialize() before reset().'));
        IC.mock.reset();
        IC.mock = null;
        IC.inited = false;
        return new Promise(function (res) { global.setTimeout(res, 0); });
    };
    ImageCaptureTest.prototype.mockImageCapture = function () { return IC.mock; };
    Object.defineProperty(global, 'ImageCaptureTest', { value: ImageCaptureTest, writable: true, configurable: true, enumerable: false });
})();
