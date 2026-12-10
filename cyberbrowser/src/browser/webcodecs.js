/*
 * webcodecs.js - WebCodecs (W3C) without codecs: VideoFrame (from pixel
 * buffers in each pixel format and from canvas image sources), its copyTo
 * with layouts, rects and the RGB conversions (YUV matrices, ranges, bit
 * depths; sRGB or Display P3 out), VideoColorSpace, EncodedVideoChunk,
 * EncodedAudioChunk, AudioData (each sample format, copyTo with the
 * conversions), and the codec interfaces, whose configurations are
 * validated and none of which is supported.  Installed by
 * platform_api_install (fn(global, window)), in windows and workers.
 */
(function (global, win) {
'use strict';
if (typeof global.VideoFrame === 'function') return;

function TE(m) { return new TypeError(m); }
function DE(name, m) { return new global.DOMException(m || name, name); }
function isObj(x) { return x !== null && (typeof x === 'object' || typeof x === 'function'); }
function getters(proto, list) {
    Object.keys(list).forEach(function (k) {
        var f = list[k];
        Object.defineProperty(f, 'name', { value: 'get ' + k });
        Object.defineProperty(proto, k, { get: f, enumerable: true, configurable: true });
    });
}
function methods(proto, list) {
    Object.keys(list).forEach(function (k) {
        var f = list[k];
        Object.defineProperty(f, 'name', { value: k });
        Object.defineProperty(proto, k, { value: f, writable: true, enumerable: true, configurable: true });
    });
}
function tag(C, name) { Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true }); }
function expose(name, C) { Object.defineProperty(global, name, { value: C, writable: true, configurable: true }); }
function need(args, n, what) {
    if (args.length < n) throw TE("Failed to execute '" + what + "': " + n + ' argument' + (n > 1 ? 's' : '') + ' required, but only ' + args.length + ' present.');
}
/* WebIDL conversions */
function enforceRange(v, bits, signed, what) {
    var x = Number(v);
    if (!isFinite(x)) throw TE(what + ' is not a finite number.');
    x = x < 0 ? Math.ceil(x) : Math.floor(x);
    var lo = signed ? -Math.pow(2, bits - 1) : 0, hi = signed ? Math.pow(2, bits - 1) - 1 : Math.pow(2, bits) - 1;
    if (x < lo || x > hi) throw TE(what + ' is outside the range.');
    return x;
}
function toU32(v) { var x = Number(v); if (!isFinite(x)) return 0; x = x < 0 ? Math.ceil(x) : Math.floor(x); x = x % 4294967296; return x < 0 ? x + 4294967296 : x; }
function toI64(v) { var x = Number(v); if (!isFinite(x)) return 0; return x < 0 ? Math.ceil(x) : Math.floor(x); }
function enumOf(v, list, what) {
    var s = String(v);
    if (list.indexOf(s) < 0) throw TE("Failed to read the '" + what + "' property: The provided value '" + s + "' is not a valid enum value.");
    return s;
}
/* (a BufferSource: its bytes as they are, a view on them) */
function viewOf(src, what) {
    if (src instanceof ArrayBuffer || (typeof SharedArrayBuffer === 'function' && src instanceof SharedArrayBuffer)) return new Uint8Array(src);
    if (ArrayBuffer.isView(src)) return new Uint8Array(src.buffer, src.byteOffset, src.byteLength);
    throw TE("Failed to execute '" + what + "': The provided value is not of type '(ArrayBuffer or ArrayBufferView)'.");
}
function detach(list) {
    if (!list) return;
    try {
        var bufs = Array.from(list);
        if (typeof global.structuredClone === 'function' && bufs.length) global.structuredClone(bufs, { transfer: bufs });
    } catch (e) { }
}
function checkTransfer(list, what) {
    if (list === undefined) return;
    var seen = [];
    Array.from(list).forEach(function (b) {
        if (!(b instanceof ArrayBuffer)) throw TE("Failed to execute '" + what + "': transfer must hold ArrayBuffers.");
        if (seen.indexOf(b) >= 0) throw DE('DataCloneError', 'An ArrayBuffer is transferred more than once.');
        seen.push(b);
    });
}

/* ================================================================ VideoColorSpace */
var PRIMARIES = ['bt709', 'bt470bg', 'smpte170m', 'bt2020', 'smpte432'];
var TRANSFERS = ['bt709', 'smpte170m', 'iec61966-2-1', 'linear', 'pq', 'hlg'];
var MATRICES = ['rgb', 'bt709', 'bt470bg', 'smpte170m', 'bt2020-ncl'];
var CS = new WeakMap();
function csInit(init) {
    var o = { primaries: null, transfer: null, matrix: null, fullRange: null };
    if (init === undefined || init === null) return o;
    if (!isObj(init)) throw TE("Failed to construct 'VideoColorSpace': The provided value is not of type 'VideoColorSpaceInit'.");
    var v = init.fullRange; if (v !== undefined && v !== null) o.fullRange = !!v;
    v = init.matrix; if (v !== undefined && v !== null) o.matrix = enumOf(v, MATRICES, 'matrix');
    v = init.primaries; if (v !== undefined && v !== null) o.primaries = enumOf(v, PRIMARIES, 'primaries');
    v = init.transfer; if (v !== undefined && v !== null) o.transfer = enumOf(v, TRANSFERS, 'transfer');
    return o;
}
function VideoColorSpace(init) {
    if (!new.target) throw TE("Failed to construct 'VideoColorSpace': Please use the 'new' operator.");
    CS.set(this, csInit(init));
}
function cs(o) { var s = CS.get(o); if (!s) throw TE('Illegal invocation'); return s; }
getters(VideoColorSpace.prototype, {
    primaries: function () { return cs(this).primaries; },
    transfer: function () { return cs(this).transfer; },
    matrix: function () { return cs(this).matrix; },
    fullRange: function () { return cs(this).fullRange; }
});
methods(VideoColorSpace.prototype, {
    toJSON: function () { var s = cs(this); return { primaries: s.primaries, transfer: s.transfer, matrix: s.matrix, fullRange: s.fullRange }; }
});
tag(VideoColorSpace, 'VideoColorSpace');
expose('VideoColorSpace', VideoColorSpace);
function makeCS(o) { var c = Object.create(VideoColorSpace.prototype); CS.set(c, { primaries: o.primaries, transfer: o.transfer, matrix: o.matrix, fullRange: o.fullRange }); return c; }
var CS_REC709 = { primaries: 'bt709', transfer: 'bt709', matrix: 'bt709', fullRange: false };
var CS_SRGB = { primaries: 'bt709', transfer: 'iec61966-2-1', matrix: 'rgb', fullRange: true };
var CS_NONE = { primaries: null, transfer: null, matrix: null, fullRange: null };

/* ================================================================ pixel formats */
/* planes: [subsample x, subsample y, bytes per sample]; bits: the depth */
function P(sx, sy, b) { return { sx: sx, sy: sy, b: b }; }
var FMT = {};
[['I420', 2, 2], ['I422', 2, 1], ['I444', 1, 1]].forEach(function (d) {
    [['', 8], ['P10', 10], ['P12', 12]].forEach(function (dd) {
        var b = dd[1] > 8 ? 2 : 1;
        FMT[d[0] + dd[0]] = { planes: [P(1, 1, b), P(d[1], d[2], b), P(d[1], d[2], b)], bits: dd[1], yuv: true, sx: d[1], sy: d[2] };
        FMT[d[0] + 'A' + dd[0]] = { planes: [P(1, 1, b), P(d[1], d[2], b), P(d[1], d[2], b), P(1, 1, b)], bits: dd[1], yuv: true, alpha: true, sx: d[1], sy: d[2] };
    });
});
FMT.NV12 = { planes: [P(1, 1, 1), P(2, 2, 2)], bits: 8, yuv: true, nv: true, sx: 2, sy: 2 };
['RGBA', 'RGBX', 'BGRA', 'BGRX'].forEach(function (f) { FMT[f] = { planes: [P(1, 1, 4)], bits: 8, rgb: true, alpha: f[3] === 'A', bgr: f[0] === 'B', sx: 1, sy: 1 }; });
var FORMAT_NAMES = Object.keys(FMT);
function noAlpha(f) {
    if (f === 'RGBA') return 'RGBX';
    if (f === 'BGRA') return 'BGRX';
    var m = /^(I4[24][04])A(P1[02])?$/.exec(f);
    return m ? m[1] + (m[2] || '') : f;
}
/* (a plane's samples across and down for a rect, and its row bytes) */
function planeDims(fm, i, w, h) {
    var p = fm.planes[i];
    var pw = Math.ceil(w / p.sx), ph = Math.ceil(h / p.sy);
    return { w: pw, h: ph, row: pw * p.b };
}

/* ================================================================ VideoFrame */
var VF = new WeakMap();
function vf(o) { var s = VF.get(o); if (!s) throw TE('Illegal invocation'); return s; }
/* a frame's resource: { format, cw, ch, planes: [Uint8Array tight rows], cs } shared by clones */
function parseRect(r, what) {
    if (!isObj(r)) throw TE(what + ' is not a DOMRectInit.');
    var x = r.x === undefined ? 0 : Number(r.x), y = r.y === undefined ? 0 : Number(r.y);
    var w = r.width === undefined ? 0 : Number(r.width), h = r.height === undefined ? 0 : Number(r.height);
    if (![x, y, w, h].every(isFinite)) throw TE(what + ' has a non-finite value.');
    if (x < 0 || y < 0) throw TE(what + ' has a negative position.');
    if (w <= 0 || h <= 0) throw TE(what + ' is empty.');
    return { x: x, y: y, width: w, height: h };
}
function checkRectIn(rect, cw, ch, fm, what) {
    if (rect.x + rect.width > cw || rect.y + rect.height > ch) throw TE(what + ' is outside the coded size.');
    if (fm && (rect.x % fm.sx || rect.y % fm.sy)) throw TE(what + ' is not sample aligned.');
    if (rect.x !== Math.floor(rect.x) || rect.y !== Math.floor(rect.y) || rect.width !== Math.floor(rect.width) || rect.height !== Math.floor(rect.height))
        throw TE(what + ' is not integral.');
}
function parseRotation(v) {
    var r = Number(v);
    if (!isFinite(r)) throw TE('rotation is not a finite number.');
    var q;
    if (Math.abs(r) >= 4503599627370496) {
        var b = BigInt(r), n = 2n * b + 90n;
        q = n >= 0n ? n / 180n : -((-n + 179n) / 180n);
        return Number(((q % 4n) + 4n) % 4n) * 90;
    }
    q = Math.floor(r / 90 + 0.5);
    return (((q % 4) + 4) % 4) * 90;
}
function rectObj(r) { return r ? new global.DOMRectReadOnly(r.x, r.y, r.width, r.height) : null; }
function makeFrame(st) {
    var f = Object.create(VideoFrame.prototype);
    VF.set(f, st);
    return f;
}
function dispOf(st, init) {
    /* (the display size: the init's, both or neither, else the visible size, turned by the rotation; its aspect
     * the source's when the visible rect changes) */
    var dw = init && init.displayWidth, dh = init && init.displayHeight;
    if ((dw === undefined) !== (dh === undefined)) throw TE('displayWidth and displayHeight must be given together.');
    if (dw !== undefined) {
        dw = enforceRange(dw, 32, false, 'displayWidth'); dh = enforceRange(dh, 32, false, 'displayHeight');
        if (!dw || !dh) throw TE('The display size is empty.');
        return [dw, dh];
    }
    return null;
}
function VideoFrame(data, init) {
    if (!new.target) throw TE("Failed to construct 'VideoFrame': Please use the 'new' operator.");
    need(arguments, 1, "construct 'VideoFrame'");
    var st;
    if (data instanceof ArrayBuffer || ArrayBuffer.isView(data) || (typeof SharedArrayBuffer === 'function' && data instanceof SharedArrayBuffer)) st = fromBuffer(data, init);
    else st = fromImage(data, init);
    VF.set(this, st);
}
function fromBuffer(data, init) {
    if (!isObj(init)) throw TE("Failed to construct 'VideoFrame': The provided value is not of type 'VideoFrameBufferInit'.");
    ['format', 'codedWidth', 'codedHeight', 'timestamp'].forEach(function (k) {
        if (init[k] === undefined) throw TE("Failed to construct 'VideoFrame': Failed to read the '" + k + "' property from 'VideoFrameBufferInit': Required member is undefined.");
    });
    var format = enumOf(init.format, FORMAT_NAMES, 'format'), fm = FMT[format];
    var cw = enforceRange(init.codedWidth, 32, false, 'codedWidth'), ch = enforceRange(init.codedHeight, 32, false, 'codedHeight');
    var ts = toI64(init.timestamp);
    var dur = init.duration === undefined ? null : enforceRange(init.duration, 53, false, 'duration');
    if (!cw || !ch) throw TE('The coded size is empty.');
    var vr = init.visibleRect === undefined ? { x: 0, y: 0, width: cw, height: ch } : parseRect(init.visibleRect, 'visibleRect');
    checkRectIn(vr, cw, ch, fm, 'visibleRect');
    var rotation = init.rotation === undefined ? 0 : parseRotation(init.rotation);
    var flip = !!init.flip;
    var disp = dispOf(null, init);
    checkTransfer(init.transfer, "construct 'VideoFrame'");
    var src = viewOf(data, "construct 'VideoFrame'");
    /* (each plane's layout: the init's, else tight) */
    var lay = layoutFor(fm, cw, ch, init.layout, 'layout');
    if (lay.size > src.byteLength) throw TE("Failed to construct 'VideoFrame': data is not large enough.");
    /* (only the visible rect is kept: the frame's coded size is its size, its visible rect at the origin) */
    var planes = fm.planes.map(function (p, i) {
        var d = planeDims(fm, i, vr.width, vr.height), out = new Uint8Array(d.row * d.h), L = lay.planes[i];
        var x0 = Math.floor(vr.x / p.sx) * p.b, y0 = Math.floor(vr.y / p.sy);
        for (var y = 0; y < d.h; y++) {
            var so = L.offset + (y0 + y) * L.stride + x0;
            out.set(src.subarray(so, so + d.row), y * d.row);
        }
        return out;
    });
    cw = vr.width; ch = vr.height;
    vr = { x: 0, y: 0, width: cw, height: ch };
    var colorSpace = init.colorSpace !== undefined && init.colorSpace !== null ? csInit(init.colorSpace) : (fm.rgb ? CS_SRGB : CS_REC709);
    detach(init.transfer);
    var res = { format: format, cw: cw, ch: ch, planes: planes };
    var st = { res: res, format: format, vr: vr, rotation: rotation, flip: flip, ts: ts, dur: dur, cs: colorSpace, closed: false,
               metadata: metadataOf(init.metadata) };
    setDisplay(st, disp);
    return st;
}
function setDisplay(st, disp) {
    if (disp) { st.dw = disp[0]; st.dh = disp[1]; return; }
    var w = st.vr.width, h = st.vr.height;
    if (st.rotation % 180) { st.dw = h; st.dh = w; } else { st.dw = w; st.dh = h; }
}
function metadataOf(m) {
    var o = {};
    if (isObj(m)) { if (m.rtpTimestamp !== undefined) o.rtpTimestamp = toU32(m.rtpTimestamp); }
    return o;
}
/* (a layout for copying or constructing: per plane {offset, stride}, the total size; TypeError for a bad one) */
function layoutFor(fm, w, h, layout, what) {
    var n = fm.planes.length, planes = [], size = 0;
    if (layout !== undefined && layout !== null) {
        var arr = Array.from(layout);
        if (arr.length !== n) throw TE(what + ' has ' + arr.length + ' planes; ' + n + ' are needed.');
        for (var i = 0; i < n; i++) {
            var L = arr[i] || {};
            var off = toU32(L.offset === undefined ? 0 : L.offset), stride = toU32(L.stride === undefined ? 0 : L.stride);
            var d = planeDims(fm, i, w, h);
            if (stride < d.row) throw TE(what + ': the stride of plane ' + i + ' is too small.');
            var end = off + stride * (d.h - 1) + d.row;
            if (end > 4294967295) throw TE(what + ': plane ' + i + ' ends past 2^32.');
            planes.push({ offset: off, stride: stride });
            /* (the size: each plane's whole rows, its last one's stride too) */
            var full = off + stride * d.h;
            if (full > size) size = full;
        }
    } else {
        for (var j = 0; j < n; j++) {
            var dj = planeDims(fm, j, w, h);
            planes.push({ offset: size, stride: dj.row });
            size += dj.row * dj.h;
        }
    }
    return { planes: planes, size: size };
}
/* ---- image sources ---- */
function isFrame(o) { return isObj(o) && VF.has(o); }
function sizeOf(img) {
    var C = function (n) { return typeof global[n] === 'function' && img instanceof global[n]; };
    if (C('ImageBitmap')) return { w: img.width, h: img.height, closedBitmap: img.width === 0 && img.height === 0 };
    if (C('OffscreenCanvas') || C('HTMLCanvasElement')) return { w: img.width, h: img.height };
    if (C('HTMLImageElement')) return { w: img.naturalWidth, h: img.naturalHeight, img: true };
    if (C('SVGImageElement')) { var b = { w: 0, h: 0 }; try { b.w = img.width.baseVal.value; b.h = img.height.baseVal.value; } catch (e) { } return b; }
    if (C('HTMLVideoElement')) return { w: img.videoWidth, h: img.videoHeight, video: true };
    return null;
}
function pixelsOf(img, w, h) {
    var c = new global.OffscreenCanvas(w, h), x = c.getContext('2d');
    x.drawImage(img, 0, 0, w, h);
    return new Uint8Array(x.getImageData(0, 0, w, h).data.buffer.slice(0));
}
function fromImage(img, init) {
    if (init !== undefined && init !== null && !isObj(init)) throw TE("Failed to construct 'VideoFrame': The provided value is not of type 'VideoFrameInit'.");
    init = init || {};
    var st, fromVF = isFrame(img);
    if (fromVF) {
        var s0 = vf(img);
        if (s0.closed) throw DE('InvalidStateError', 'The VideoFrame is closed.');
        st = { res: s0.res, format: s0.format, vr: s0.vr, rotation: s0.rotation, flip: s0.flip, ts: s0.ts, dur: s0.dur, cs: s0.cs,
               closed: false, metadata: Object.assign({}, s0.metadata) };
        var fm0 = FMT[s0.format];
        if (init.visibleRect !== undefined) { st.vr = parseRect(init.visibleRect, 'visibleRect'); checkRectIn(st.vr, s0.res.cw, s0.res.ch, fm0, 'visibleRect'); }
        if (init.timestamp !== undefined) st.ts = toI64(init.timestamp);
        if (init.duration !== undefined) st.dur = enforceRange(init.duration, 53, false, 'duration');
        /* (the init's rotation after the base's flip: subtracted from a flipped base's, WebCodecs "VideoFrame constructor") */
        if (init.rotation !== undefined) st.rotation = (((s0.flip ? s0.rotation - parseRotation(init.rotation) : s0.rotation + parseRotation(init.rotation)) % 360) + 360) % 360;
        if (init.flip !== undefined && init.flip) st.flip = !s0.flip;
        if (init.metadata !== undefined) st.metadata = metadataOf(init.metadata);
        var disp0 = dispOf(null, init);
        if (disp0) { st.dw = disp0[0]; st.dh = disp0[1]; }
        else if (init.visibleRect !== undefined) {
            /* (the source's display scale kept for the new visible rect, Webcodecs 9.4.3 "initialize visible rect and display size") */
            var turned = s0.rotation % 180 !== 0;
            var sx = (turned ? s0.dh : s0.dw) / s0.vr.width, sy = (turned ? s0.dw : s0.dh) / s0.vr.height;
            var w2 = Math.round(st.vr.width * sx), h2 = Math.round(st.vr.height * sy);
            if (!w2 || !h2) throw TE('The display size rounds to zero.');
            if (st.rotation % 180) { st.dw = h2; st.dh = w2; } else { st.dw = w2; st.dh = h2; }
        } else if ((st.rotation - s0.rotation) % 180) { st.dw = s0.dh; st.dh = s0.dw; }
        else { st.dw = s0.dw; st.dh = s0.dh; }
        if (init.alpha === 'discard') st.format = noAlpha(st.format);
        return st;
    }
    var sz = isObj(img) ? sizeOf(img) : null;
    if (!sz) throw TE("Failed to construct 'VideoFrame': The provided value is not of type '(CSSImageValue or HTMLCanvasElement or HTMLImageElement or HTMLVideoElement or ImageBitmap or OffscreenCanvas or SVGImageElement or VideoFrame)'.");
    if (sz.closedBitmap) throw DE('InvalidStateError', 'The ImageBitmap is closed.');
    if (sz.video && img.readyState < 2) throw DE('InvalidStateError', 'The video has no frame.');
    if (!sz.w || !sz.h) throw DE('InvalidStateError', 'The image has no size.');
    var ts;
    if (init.timestamp === undefined) {
        if (!sz.video) throw TE("Failed to construct 'VideoFrame': timestamp is required.");
        ts = Math.round(img.currentTime * 1e6);
    } else ts = toI64(init.timestamp);
    var w = sz.w, h = sz.h;
    var px = pixelsOf(img, w, h);
    var vr = init.visibleRect === undefined ? { x: 0, y: 0, width: w, height: h } : parseRect(init.visibleRect, 'visibleRect');
    checkRectIn(vr, w, h, FMT.RGBA, 'visibleRect');
    var format = init.alpha === 'discard' ? 'RGBX' : 'RGBA';
    if (init.alpha !== undefined) enumOf(init.alpha, ['keep', 'discard'], 'alpha');
    st = { res: { format: 'RGBA', cw: w, ch: h, planes: [px] }, format: format, vr: vr, rotation: init.rotation === undefined ? 0 : parseRotation(init.rotation),
           flip: !!init.flip, ts: ts, dur: init.duration === undefined ? null : enforceRange(init.duration, 53, false, 'duration'),
           cs: CS_SRGB, closed: false, metadata: metadataOf(init.metadata) };
    setDisplay(st, dispOf(null, init));
    return st;
}
/* ---- reading ---- */
function closedState(f) { var s = vf(f); return s.closed; }
getters(VideoFrame.prototype, {
    format: function () { var s = vf(this); return s.closed ? null : s.format; },
    codedWidth: function () { var s = vf(this); return s.closed ? 0 : s.res.cw; },
    codedHeight: function () { var s = vf(this); return s.closed ? 0 : s.res.ch; },
    codedRect: function () { var s = vf(this); return s.closed ? null : rectObj({ x: 0, y: 0, width: s.res.cw, height: s.res.ch }); },
    visibleRect: function () { var s = vf(this); return s.closed ? null : rectObj(s.vr); },
    rotation: function () { return vf(this).rotation; },
    flip: function () { return vf(this).flip; },
    displayWidth: function () { var s = vf(this); return s.closed ? 0 : s.dw; },
    displayHeight: function () { var s = vf(this); return s.closed ? 0 : s.dh; },
    duration: function () { return vf(this).dur; },
    timestamp: function () { return vf(this).ts; },
    colorSpace: function () { var s = vf(this); return makeCS(s.closed ? CS_NONE : s.cs); }
});
/* (copyTo's options: the rect, the format and color space out, the layout) */
var RGB_OUT = ['RGBA', 'RGBX', 'BGRA', 'BGRX'];
function copyPlan(s, options, what) {
    var o = options === undefined || options === null ? {} : options;
    if (!isObj(o)) throw TE(what + ': options is not an object.');
    var out = s.format;
    if (o.format !== undefined) {
        var f = enumOf(o.format, FORMAT_NAMES, 'format');
        if (f !== s.format && RGB_OUT.indexOf(f) < 0) throw DE('NotSupportedError', 'Conversion to ' + f + ' is not supported.');
        out = f;
    }
    var space = o.colorSpace === undefined ? 'srgb' : enumOf(o.colorSpace, ['srgb', 'display-p3'], 'colorSpace');
    var fm = FMT[s.format], ofm = FMT[out];
    var rect = o.rect === undefined ? s.vr : parseRect(o.rect, 'rect');
    checkRectIn(rect, s.res.cw, s.res.ch, fm, 'rect');
    var lay = layoutFor(ofm, rect.width, rect.height, o.layout, 'layout');
    return { rect: rect, out: out, space: space, lay: lay, convert: out !== s.format || (space === 'display-p3' && RGB_OUT.indexOf(out) >= 0) };
}
methods(VideoFrame.prototype, {
    metadata: function () { var s = vf(this); if (s.closed) throw DE('InvalidStateError', 'The VideoFrame is closed.'); return Object.assign({}, s.metadata); },
    allocationSize: function (options) {
        var s = vf(this);
        if (s.closed) throw DE('InvalidStateError', 'The VideoFrame is closed.');
        return copyPlan(s, options, "Failed to execute 'allocationSize' on 'VideoFrame'").lay.size;
    },
    copyTo: function (destination, options) {
        var s;
        try { s = vf(this); } catch (e) { return Promise.reject(e); }
        if (s.closed) return Promise.reject(DE('InvalidStateError', 'The VideoFrame is closed.'));
        try {
            if (arguments.length < 1) throw TE("Failed to execute 'copyTo' on 'VideoFrame': 1 argument required, but only 0 present.");
            var dst = viewOf(destination, "copyTo' on 'VideoFrame");
            var plan = copyPlan(s, options, "Failed to execute 'copyTo' on 'VideoFrame'");
            if (plan.lay.size > dst.byteLength) throw TE("Failed to execute 'copyTo' on 'VideoFrame': The destination buffer is not large enough.");
            if (plan.convert) writeRGB(s, plan, dst);
            else writePlanes(s, plan, dst);
            return Promise.resolve(plan.lay.planes.map(function (p) { return { offset: p.offset, stride: p.stride }; }));
        } catch (e) { return Promise.reject(e); }
    },
    clone: function () {
        var s = vf(this);
        if (s.closed) throw DE('InvalidStateError', 'The VideoFrame is closed.');
        return makeFrame(Object.assign({}, s, { metadata: Object.assign({}, s.metadata) }));
    },
    close: function () { var s = vf(this); s.closed = true; s.res = null; }
});
tag(VideoFrame, 'VideoFrame');
expose('VideoFrame', VideoFrame);

function writePlanes(s, plan, dst) {
    var fm = FMT[s.format], r = plan.rect, res = s.res, alphaDrop = s.format !== res.format;
    fm.planes.forEach(function (p, i) {
        var full = planeDims(fm, i, res.cw, res.ch), d = planeDims(fm, i, r.width, r.height), L = plan.lay.planes[i];
        var x0 = Math.floor(r.x / p.sx) * p.b, y0 = Math.floor(r.y / p.sy);
        var srcPlane = res.planes[i];
        for (var y = 0; y < d.h; y++) {
            var so = (y0 + y) * full.row + x0;
            dst.set(srcPlane.subarray(so, so + d.row), L.offset + y * L.stride);
            /* (RGBX and BGRX: the padding byte written opaque) */
            if (fm.rgb && !fm.alpha) for (var k = 3; k < d.row; k += 4) dst[L.offset + y * L.stride + k] = 255;
        }
    });
}
/* ---- YUV and RGB to RGB (8 bits), sRGB or Display P3 ---- */
var KRB = { bt709: [0.2126, 0.0722], bt470bg: [0.299, 0.114], smpte170m: [0.299, 0.114], 'bt2020-ncl': [0.2627, 0.0593] };
function srgbToLin(c) { return c <= 0.04045 ? c / 12.92 : Math.pow((c + 0.055) / 1.055, 2.4); }
function linToSrgb(c) { return c <= 0.0031308 ? 12.92 * c : 1.055 * Math.pow(c, 1 / 2.4) - 0.055; }
/* (linear sRGB to linear Display P3, both D65) */
var M_P3 = [[0.8224621, 0.1775380, 0.0000000], [0.0331941, 0.9668058, 0.0000000], [0.0170827, 0.0723974, 0.9105199]];
function toP3(rgb) {
    var l = [srgbToLin(rgb[0] / 255), srgbToLin(rgb[1] / 255), srgbToLin(rgb[2] / 255)];
    return M_P3.map(function (row) { return Math.round(255 * linToSrgb(Math.max(0, Math.min(1, row[0] * l[0] + row[1] * l[1] + row[2] * l[2])))); });
}
function clamp8(x) { return x < 0 ? 0 : x > 255 ? 255 : Math.round(x); }
function sampleAt(plane, row, b, x, y) {
    var o = y * row + x * b;
    return b === 2 ? plane[o] | (plane[o + 1] << 8) : plane[o];
}
/* the frame's pixel at (x, y) of its coded rect: [r, g, b, a] (8 bits, the frame's own color space) */
function pixelReader(s) {
    var fm = FMT[s.res.format], res = s.res, keepAlpha = FMT[s.format].alpha;
    if (fm.rgb) {
        var row = res.cw * 4, pl = res.planes[0], bgr = fm.bgr;
        return function (x, y) {
            var o = y * row + x * 4;
            return bgr ? [pl[o + 2], pl[o + 1], pl[o], keepAlpha ? pl[o + 3] : 255] : [pl[o], pl[o + 1], pl[o + 2], keepAlpha ? pl[o + 3] : 255];
        };
    }
    var c = s.cs || CS_REC709;
    var full = !!c.fullRange, max = (1 << fm.bits) - 1, sh = fm.bits - 8;
    var kr, kb, rgbMatrix = c.matrix === 'rgb';
    var k = KRB[c.matrix] || KRB.bt709;
    kr = k[0]; kb = k[1];
    var kg = 1 - kr - kb;
    var rows = fm.planes.map(function (p, i) { return planeDims(fm, i, res.cw, res.ch).row; });
    var P0 = fm.planes;
    return function (x, y) {
        var Y = sampleAt(res.planes[0], rows[0], P0[0].b, x, y), U, V, A = 255;
        if (fm.nv) {
            var o = Math.floor(y / 2) * rows[1] + Math.floor(x / 2) * 2;
            U = res.planes[1][o]; V = res.planes[1][o + 1];
        } else {
            U = sampleAt(res.planes[1], rows[1], P0[1].b, Math.floor(x / P0[1].sx), Math.floor(y / P0[1].sy));
            V = sampleAt(res.planes[2], rows[2], P0[2].b, Math.floor(x / P0[2].sx), Math.floor(y / P0[2].sy));
        }
        if (fm.alpha && keepAlpha) A = clamp8(sampleAt(res.planes[3], rows[3], P0[3].b, x, y) * 255 / max);
        var yy, cb, cr;
        if (full) { yy = Y / max; cb = (U - (128 << sh)) / max; cr = (V - (128 << sh)) / max; }
        else { yy = (Y - (16 << sh)) / (219 << sh); cb = (U - (128 << sh)) / (224 << sh); cr = (V - (128 << sh)) / (224 << sh); }
        if (rgbMatrix) {
            var nr = full ? V / max : (V - (16 << sh)) / (219 << sh), nb = full ? U / max : (U - (16 << sh)) / (219 << sh);
            return [clamp8(255 * nr), clamp8(255 * yy), clamp8(255 * nb), A];
        }
        var r = yy + 2 * (1 - kr) * cr, b = yy + 2 * (1 - kb) * cb, g = (yy - kr * r - kb * b) / kg;
        return [clamp8(255 * r), clamp8(255 * g), clamp8(255 * b), A];
    };
}
function writeRGB(s, plan, dst) {
    var read = pixelReader(s), r = plan.rect, L = plan.lay.planes[0], out = plan.out;
    var bgr = out[0] === 'B', alpha = out[3] === 'A', p3 = plan.space === 'display-p3';
    for (var y = 0; y < r.height; y++) {
        for (var x = 0; x < r.width; x++) {
            var px = read(r.x + x, r.y + y);
            if (p3) { var q = toP3(px); px = [q[0], q[1], q[2], px[3]]; }
            var o = L.offset + y * L.stride + x * 4;
            dst[o] = bgr ? px[2] : px[0]; dst[o + 1] = px[1]; dst[o + 2] = bgr ? px[0] : px[2]; dst[o + 3] = alpha ? px[3] : 255;
        }
    }
}
/* (for drawImage and the like, canvas_api.js: the frame as an sRGB canvas of its display size, turned and flipped) */
Object.defineProperty(global, '__cyberVideoFrameCanvas', { configurable: true, writable: true, value: function (f) {
    if (!isFrame(f)) return undefined;
    var s = vf(f);
    if (s.closed) return null;
    if (typeof global.OffscreenCanvas !== 'function') return null;
    var vw = s.vr.width, vh = s.vr.height, read = pixelReader(s);
    var c = new global.OffscreenCanvas(vw, vh), x = c.getContext('2d'), im = x.createImageData(vw, vh), d = im.data;
    for (var y = 0; y < vh; y++) for (var xx = 0; xx < vw; xx++) {
        var px = read(s.vr.x + xx, s.vr.y + y), o = (y * vw + xx) * 4;
        d[o] = px[0]; d[o + 1] = px[1]; d[o + 2] = px[2]; d[o + 3] = px[3];
    }
    x.putImageData(im, 0, 0);
    if (!s.rotation && !s.flip && s.dw === vw && s.dh === vh) return c;
    var out = new global.OffscreenCanvas(s.dw, s.dh), ox = out.getContext('2d');
    ox.translate(s.dw / 2, s.dh / 2);
    ox.rotate(s.rotation * Math.PI / 180);
    if (s.flip) ox.scale(-1, 1);
    var turned = s.rotation % 180 !== 0, bw = turned ? s.dh : s.dw, bh = turned ? s.dw : s.dh;
    ox.drawImage(c, -bw / 2, -bh / 2, bw, bh);
    return out;
} });

/* ================================================================ encoded chunks */
function chunkClass(name, types) {
    var ST = new WeakMap();
    function C(init) {
        if (!new.target) throw TE("Failed to construct '" + name + "': Please use the 'new' operator.");
        need(arguments, 1, "construct '" + name + "'");
        if (!isObj(init)) throw TE("Failed to construct '" + name + "': The provided value is not an object.");
        ['type', 'timestamp', 'data'].forEach(function (k) {
            if (init[k] === undefined) throw TE("Failed to construct '" + name + "': Failed to read the '" + k + "' property: Required member is undefined.");
        });
        var type = enumOf(init.type, types, 'type');
        var ts = toI64(init.timestamp);
        var dur = init.duration === undefined ? null : enforceRange(init.duration, 53, false, 'duration');
        checkTransfer(init.transfer, "construct '" + name + "'");
        var bytes = viewOf(init.data, "construct '" + name + "'").slice();
        detach(init.transfer);
        ST.set(this, { type: type, ts: ts, dur: dur, data: bytes });
    }
    function st(o) { var s = ST.get(o); if (!s) throw TE('Illegal invocation'); return s; }
    getters(C.prototype, {
        type: function () { return st(this).type; },
        timestamp: function () { return st(this).ts; },
        duration: function () { return st(this).dur; },
        byteLength: function () { return st(this).data.byteLength; }
    });
    methods(C.prototype, {
        copyTo: function (destination) {
            var s = st(this);
            need(arguments, 1, "execute 'copyTo' on '" + name + "'");
            var d = viewOf(destination, "copyTo' on '" + name);
            if (d.byteLength < s.data.byteLength) throw TE("Failed to execute 'copyTo' on '" + name + "': The destination buffer is too small.");
            d.set(s.data);
        }
    });
    tag(C, name);
    expose(name, C);
    return C;
}
chunkClass('EncodedVideoChunk', ['key', 'delta']);
chunkClass('EncodedAudioChunk', ['key', 'delta']);

/* ================================================================ AudioData */
var AFMT = { 'u8': [1, false], 's16': [2, false], 's32': [4, false], 'f32': [4, false],
             'u8-planar': [1, true], 's16-planar': [2, true], 's32-planar': [4, true], 'f32-planar': [4, true] };
var AD = new WeakMap();
function ad(o) { var s = AD.get(o); if (!s) throw TE('Illegal invocation'); return s; }
function readSample(fmt, view, i) {
    var t = fmt.replace('-planar', '');
    if (t === 'u8') return (view.getUint8(i) - 128) / 128;
    if (t === 's16') return view.getInt16(i * 2, true) / 32768;
    if (t === 's32') return view.getInt32(i * 4, true) / 2147483648;
    return view.getFloat32(i * 4, true);
}
function rawSample(fmt, view, i) {
    var t = fmt.replace('-planar', '');
    if (t === 'u8') return view.getUint8(i);
    if (t === 's16') return view.getInt16(i * 2, true);
    if (t === 's32') return view.getInt32(i * 4, true);
    return view.getFloat32(i * 4, true);
}
function convertSample(srcT, v, dstT) {
    /* (integer to integer by shifting; through float otherwise) */
    if (srcT === dstT) return v;
    var I = { u8: 8, s16: 16, s32: 32 };
    if (I[srcT] && I[dstT]) {
        var sv = srcT === 'u8' ? v - 128 : v, sb = I[srcT], db = I[dstT];
        var out = db > sb ? sv * Math.pow(2, db - sb) : Math.floor(sv / Math.pow(2, sb - db));
        return dstT === 'u8' ? out + 128 : out;
    }
    var f = srcT === 'u8' ? (v - 128) / 128 : srcT === 's16' ? v / 32768 : srcT === 's32' ? v / 2147483648 : v;
    if (dstT === 'f32') return f;
    if (f > 1) f = 1; if (f < -1) f = -1;
    if (dstT === 'u8') return Math.max(0, Math.min(255, Math.floor(f < 0 ? f * 128 + 128 : f * 127 + 128)));
    if (dstT === 's16') return Math.max(-32768, Math.min(32767, Math.floor(f < 0 ? f * 32768 : f * 32767)));
    return Math.max(-2147483648, Math.min(2147483647, Math.floor(f < 0 ? f * 2147483648 : f * 2147483647)));
}
function writeSample(t, view, i, v) {
    if (t === 'u8') view.setUint8(i, v);
    else if (t === 's16') view.setInt16(i * 2, v, true);
    else if (t === 's32') view.setInt32(i * 4, v, true);
    else view.setFloat32(i * 4, v, true);
}
function AudioData(init) {
    if (!new.target) throw TE("Failed to construct 'AudioData': Please use the 'new' operator.");
    need(arguments, 1, "construct 'AudioData'");
    if (!isObj(init)) throw TE("Failed to construct 'AudioData': The provided value is not an object.");
    ['format', 'sampleRate', 'numberOfFrames', 'numberOfChannels', 'timestamp', 'data'].forEach(function (k) {
        if (init[k] === undefined) throw TE("Failed to construct 'AudioData': Failed to read the '" + k + "' property from 'AudioDataInit': Required member is undefined.");
    });
    var fmt = enumOf(init.format, Object.keys(AFMT), 'format');
    var rate = Number(init.sampleRate);
    if (!isFinite(rate)) throw TE("Failed to construct 'AudioData': sampleRate is not finite.");
    var frames = enforceRange(init.numberOfFrames, 32, false, 'numberOfFrames'), chans = enforceRange(init.numberOfChannels, 32, false, 'numberOfChannels');
    if (!(rate > 0)) throw TE("Failed to construct 'AudioData': sampleRate must be positive.");
    if (!frames) throw TE("Failed to construct 'AudioData': numberOfFrames must be positive.");
    if (!chans) throw TE("Failed to construct 'AudioData': numberOfChannels must be positive.");
    checkTransfer(init.transfer, "construct 'AudioData'");
    var src = viewOf(init.data, "construct 'AudioData'");
    var need_ = frames * chans * AFMT[fmt][0];
    if (src.byteLength < need_) throw TE("Failed to construct 'AudioData': data is too small.");
    var bytes = src.slice(0, need_);
    detach(init.transfer);
    AD.set(this, { fmt: fmt, rate: rate, frames: frames, chans: chans, ts: toI64(init.timestamp), bytes: bytes, closed: false });
}
getters(AudioData.prototype, {
    format: function () { var s = ad(this); return s.closed ? null : s.fmt; },
    sampleRate: function () { var s = ad(this); return s.closed ? 0 : s.rate; },
    numberOfFrames: function () { var s = ad(this); return s.closed ? 0 : s.frames; },
    numberOfChannels: function () { var s = ad(this); return s.closed ? 0 : s.chans; },
    duration: function () { var s = ad(this); return s.closed ? 0 : s.frames / s.rate * 1000000; },
    timestamp: function () { return ad(this).ts; }
});
function audioCopyPlan(s, options, what) {
    if (!isObj(options)) throw TE(what + ': options is required.');
    if (options.planeIndex === undefined) throw TE(what + ": Failed to read the 'planeIndex' property: Required member is undefined.");
    var dstFmt = options.format === undefined ? s.fmt : enumOf(options.format, Object.keys(AFMT), 'format');
    var planar = AFMT[dstFmt][1];
    var plane = enforceRange(options.planeIndex, 32, false, 'planeIndex');
    if ((planar && plane >= s.chans) || (!planar && plane >= 1)) throw new RangeError(what + ': planeIndex is out of range.');
    var off = options.frameOffset === undefined ? 0 : enforceRange(options.frameOffset, 32, false, 'frameOffset');
    if (off >= s.frames) throw new RangeError(what + ': frameOffset is out of range.');
    var count = options.frameCount === undefined ? s.frames - off : enforceRange(options.frameCount, 32, false, 'frameCount');
    if (count > s.frames - off) throw new RangeError(what + ': frameCount is too large.');
    var elems = planar ? count : count * s.chans;
    return { fmt: dstFmt, planar: planar, plane: plane, off: off, count: count, size: elems * AFMT[dstFmt][0] };
}
methods(AudioData.prototype, {
    allocationSize: function (options) {
        var s = ad(this);
        if (s.closed) throw DE('InvalidStateError', 'The AudioData is closed.');
        return audioCopyPlan(s, options, "Failed to execute 'allocationSize' on 'AudioData'").size;
    },
    copyTo: function (destination, options) {
        var s = ad(this);
        if (s.closed) throw DE('InvalidStateError', 'The AudioData is closed.');
        need(arguments, 2, "execute 'copyTo' on 'AudioData'");
        var plan = audioCopyPlan(s, options, "Failed to execute 'copyTo' on 'AudioData'");
        var d = viewOf(destination, "copyTo' on 'AudioData");
        if (d.byteLength < plan.size) throw new RangeError("Failed to execute 'copyTo' on 'AudioData': The destination buffer is too small.");
        var sv = new DataView(s.bytes.buffer, s.bytes.byteOffset, s.bytes.byteLength), dv = new DataView(d.buffer, d.byteOffset, d.byteLength);
        var sp = AFMT[s.fmt][1], st = s.fmt.replace('-planar', ''), dt = plan.fmt.replace('-planar', '');
        function srcIndex(ch, fr) { return sp ? ch * s.frames + fr : fr * s.chans + ch; }
        var k = 0;
        if (plan.planar) {
            for (var f = 0; f < plan.count; f++) writeSample(dt, dv, k++, convertSample(st, rawSample(s.fmt, sv, srcIndex(plan.plane, plan.off + f)), dt));
        } else {
            for (var f2 = 0; f2 < plan.count; f2++)
                for (var c = 0; c < s.chans; c++) writeSample(dt, dv, k++, convertSample(st, rawSample(s.fmt, sv, srcIndex(c, plan.off + f2)), dt));
        }
    },
    clone: function () {
        var s = ad(this);
        if (s.closed) throw DE('InvalidStateError', 'The AudioData is closed.');
        var c = Object.create(AudioData.prototype);
        AD.set(c, Object.assign({}, s));
        return c;
    },
    close: function () { var s = ad(this); s.closed = true; s.bytes = new Uint8Array(0); }
});
tag(AudioData, 'AudioData');
expose('AudioData', AudioData);

/* ================================================================ codecs: PCM audio decoders (pcm-u8/s16/s24/s32/f32,
 * ulaw, alaw, WebCodecs PCM registration); the rest not supported */
function ulawToS16(u) {
    u = ~u & 0xff;
    var sign = u & 0x80, exp = (u >> 4) & 7, man = u & 0x0f;
    var v = ((man << 3) + 0x84) << exp;
    v -= 0x84;
    return sign ? -v : v;
}
function alawToS16(a) {
    a ^= 0x55;
    var sign = a & 0x80, exp = (a >> 4) & 7, man = a & 0x0f, v;
    if (exp === 0) v = (man << 4) + 8;
    else v = ((man << 4) + 0x108) << (exp - 1);
    return sign ? v : -v;
}
var PCM_DEC = {
    'pcm-u8': { bps: 1, out: 'u8', read: function (dv, i) { return dv.getUint8(i); }, write: function (dv, i, v) { dv.setUint8(i, v); }, ob: 1 },
    'pcm-s16': { bps: 2, out: 's16', read: function (dv, i) { return dv.getInt16(i, true); }, write: function (dv, i, v) { dv.setInt16(i, v, true); }, ob: 2 },
    'pcm-s24': { bps: 3, out: 's32', read: function (dv, i) { var v = dv.getUint8(i) | (dv.getUint8(i + 1) << 8) | (dv.getUint8(i + 2) << 16); return (v << 8); }, write: function (dv, i, v) { dv.setInt32(i, v, true); }, ob: 4 },
    'pcm-s32': { bps: 4, out: 's32', read: function (dv, i) { return dv.getInt32(i, true); }, write: function (dv, i, v) { dv.setInt32(i, v, true); }, ob: 4 },
    'pcm-f32': { bps: 4, out: 'f32', read: function (dv, i) { return dv.getFloat32(i, true); }, write: function (dv, i, v) { dv.setFloat32(i, v, true); }, ob: 4 },
    'ulaw': { bps: 1, out: 's16', read: function (dv, i) { return ulawToS16(dv.getUint8(i)); }, write: function (dv, i, v) { dv.setInt16(i, v, true); }, ob: 2 },
    'alaw': { bps: 1, out: 's16', read: function (dv, i) { return alawToS16(dv.getUint8(i)); }, write: function (dv, i, v) { dv.setInt16(i, v, true); }, ob: 2 }
};
/* (the engine's decoders, platform_api.c over ffmpeg: H.264 and VP9 video, AAC and Opus audio) */
/* (a video codec string as WebCodecs' registrations define it: avc1/avc3.PPCCLL of a known profile and level;
 * vp09.PP.LL.DD[.CC...] with the profile's bit depths and chroma subsampling) */
var AVC_PROFILES = [0x42, 0x4d, 0x58, 0x64, 0x6e, 0x7a, 0xf4];
var AVC_LEVELS = [10, 11, 12, 13, 20, 21, 22, 30, 31, 32, 40, 41, 42, 50, 51, 52, 60, 61, 62];
var VP9_LEVELS = [10, 11, 20, 21, 30, 31, 40, 41, 50, 51, 52, 60, 61, 62];
function videoCodecValid(c) {
    if (c === 'vp8') return true;
    var m = /^avc[13]\.([0-9A-Fa-f]{2})([0-9A-Fa-f]{2})([0-9A-Fa-f]{2})$/.exec(c);
    if (m) return AVC_PROFILES.indexOf(parseInt(m[1], 16)) >= 0 && AVC_LEVELS.indexOf(parseInt(m[3], 16)) >= 0;
    m = /^vp09\.(\d\d)\.(\d\d)\.(\d\d)(?:\.(\d\d)(?:\.(\d\d)){0,4})?$/.exec(c);
    if (!m) return false;
    var prof = +m[1], lvl = +m[2], depth = +m[3], cs = m[4] === undefined ? 1 : +m[4];
    if (prof > 3 || VP9_LEVELS.indexOf(lvl) < 0 || [8, 10, 12].indexOf(depth) < 0 || cs > 3) return false;
    if (prof <= 1 && depth !== 8) return false;
    if (prof >= 2 && depth === 8) return false;
    var c420 = cs <= 1;
    if ((prof === 0 || prof === 2) && !c420) return false;
    if ((prof === 1 || prof === 3) && c420) return false;
    return true;
}
function nativeSupported(name, config) {
    if (!config || typeof global.__cyberCodecSupported !== 'function') return false;
    if (name === 'VideoDecoder') return videoCodecValid(String(config.codec)) && global.__cyberCodecSupported(1, String(config.codec));
    if (name === 'AudioDecoder') return !PCM_DEC[config.codec] && global.__cyberCodecSupported(0, String(config.codec));
    return false;
}
function nativeCodec(name, config) {
    var video = name === 'VideoDecoder' ? 1 : 0, desc = null;
    if (config.description !== undefined) { var dv = viewOf(config.description, 'description'); desc = dv.slice().buffer; }
    var id = global.__cyberCodecOpen(video, String(config.codec), desc, video ? 0 : config.sampleRate, video ? 0 : config.numberOfChannels);
    if (id < 0) return null;
    /* (each chunk's timestamp and duration, in decode order: an output's duration the one its chunk had) */
    var pending = [];
    var aw = config.displayAspectWidth, ah = config.displayAspectHeight;
    var make = function (o) {
        var dur = null;
        for (var i = 0; i < pending.length; i++) if (pending[i].ts === o.pts) { dur = pending[i].dur; pending.splice(0, i + 1); break; }
        if (video) {
            var init = { format: 'I420', codedWidth: o.width, codedHeight: o.height, timestamp: o.pts };
            if (dur !== null) init.duration = dur;
            if (aw && ah) { init.displayHeight = o.height; init.displayWidth = Math.max(1, Math.round(o.height * aw / ah)); }
            if (config.colorSpace && typeof config.colorSpace === 'object') init.colorSpace = config.colorSpace;
            return new global.VideoFrame(o.data, init);
        }
        /* (a decoder's pre-skip moves its pts: the chunk's own timestamp, the output of the oldest chunk not yet out) */
        var ats = o.pts;
        if (dur === null && pending.length) { ats = pending[0].ts; pending.shift(); }
        return new global.AudioData({ format: 'f32-planar', sampleRate: o.rate, numberOfFrames: o.frames, numberOfChannels: o.channels, timestamp: ats, data: o.data });
    };
    return {
        decode: function (chunk) {
            var n = chunk.byteLength;
            if (!n) throw DE('EncodingError', 'The chunk is empty.');
            var src = new Uint8Array(n);
            chunk.copyTo(src);
            pending.push({ ts: chunk.timestamp, dur: chunk.duration });
            if (pending.length > 256) pending.shift();
            var outs = global.__cyberCodecDecode(id, src.buffer, chunk.timestamp, chunk.duration === null ? 0 : chunk.duration);
            if (!outs) throw DE('EncodingError', 'Decoding failed.');
            return outs.map(make);
        },
        flush: function () {
            var outs = global.__cyberCodecDecode(id, null, 0, 0);
            if (!outs) throw DE('EncodingError', 'Decoding failed.');
            var r = outs.map(make);
            pending = [];
            return r;
        },
        close: function () { if (id >= 0) { global.__cyberCodecClose(id); id = -1; } }
    };
}
/* (the engine's own video "codec": no compression, a chunk the frame's RGBX pixels at the configured size after a
 * "CYBR" header; what it encodes its decoder gives back, other chunks go to the native decoder) */
var RAW_MAGIC = [0x43, 0x59, 0x42, 0x52];
function rawVideoCodec(c) { c = String(c); return c === 'vp8' || (/^(vp09|avc[13])\./.test(c) && videoCodecValid(c)) || (/^av01\./.test(c) && av1Valid(c)); }
/* (av1's codec string: a profile 0 to 2, a known level, a tier, 8, 10 or 12 bits) */
function av1Valid(c) { var m = /^av01\.([0-2])\.(\d\d)([MH])\.(08|10|12)(\..*)?$/.exec(c); return !!m && (+m[2] <= 23 || +m[2] === 31); }
/* (an encoder configuration this codec takes: sizes up to 16384, single-layer scalability, H.264's even sizes) */
function rawEncoderOk(config) {
    var c = String(config.codec), w = config.width >>> 0, h = config.height >>> 0;
    if (!rawVideoCodec(c) || !w || !h || w > 16384 || h > 16384) return false;
    if (config.scalabilityMode !== undefined && !/^L1T[1-3]$/.test(String(config.scalabilityMode))) return false;
    if (/^avc/.test(c) && ((w & 1) || (h & 1))) return false;
    return true;
}
function rawEncoder(config) {
    var W = config.width >>> 0, H = config.height >>> 0, sentConfig = false, nth = 0;
    /* (temporal layers, L1T2 0 1 0 1, L1T3 0 2 1 2: each chunk's layer in its metadata) */
    var tl = /^L1T([23])$/.exec(String(config.scalabilityMode || '')), layers = tl ? +tl[1] : 1;
    return {
        decode: function (frame) {
            var sw = frame.codedWidth, sh = frame.codedHeight;
            var src = new Uint8Array(frame.allocationSize({ format: 'RGBX' }));
            var lay = null;
            frame.copyTo(src, { format: 'RGBX' }).then(function (l) { lay = l; }, function () { });
            var stride = sw * 4;
            /* (the frame's color space in the chunk too, as a bitstream carries it: JSON after the size) */
            var csf = frame.colorSpace, csx = csf && typeof csf.toJSON === 'function' ? csf.toJSON() : {};
            var csb = new TextEncoder().encode(JSON.stringify(csx)), HD = 16 + csb.length;
            var out = new Uint8Array(HD + W * H * 4);
            out.set(RAW_MAGIC, 0);
            var dv = new DataView(out.buffer);
            dv.setUint32(4, W, true); dv.setUint32(8, H, true); dv.setUint32(12, csb.length, true);
            out.set(csb, 16);
            for (var y = 0; y < H; y++) {
                var sy = Math.min(sh - 1, Math.floor((y + 0.5) * sh / H));
                for (var x = 0; x < W; x++) {
                    var sx = Math.min(sw - 1, Math.floor((x + 0.5) * sw / W)), si = sy * stride + sx * 4, di = HD + (y * W + x) * 4;
                    out[di] = src[si]; out[di + 1] = src[si + 1]; out[di + 2] = src[si + 2]; out[di + 3] = 255;
                }
            }
            void lay;
            var init = { type: 'key', timestamp: frame.timestamp, data: out };
            if (frame.duration !== null && frame.duration !== undefined) init.duration = frame.duration;
            var chunk = new global.EncodedVideoChunk(init);
            var meta = {};
            if (layers > 1) { var ph = nth % (layers === 2 ? 2 : 4); meta.svc = { temporalLayerId: layers === 2 ? ph : ph === 0 ? 0 : ph === 2 ? 1 : 2 }; }
            nth++;
            if (!sentConfig) {
                sentConfig = true;
                /* (its color space, the first frame's; H.264 in avc format an avcC description, annexb none) */
                var cs0 = frame.colorSpace, csj = cs0 && typeof cs0.toJSON === 'function' ? cs0.toJSON() : { primaries: 'bt709', transfer: 'iec61966-2-1', matrix: 'rgb', fullRange: true };
                meta.decoderConfig = { codec: String(config.codec), codedWidth: W, codedHeight: H, colorSpace: csj };
                if (/^avc/.test(String(config.codec)) && !(config.avc && config.avc.format === 'annexb')) {
                    var avcc = new Uint8Array([1, 0x42, 0x00, 0x1e, 0xff, 0xe0, 0x00, 0x00]);
                    meta.decoderConfig.description = avcc.buffer;
                }
            }
            return [{ __args: [chunk, meta] }];
        }
    };
}
/* (what a codec string's profile decodes to: 4:4:4 or 10-bit planes; null for 8-bit 4:2:0, given as RGBX here) */
function rawOutFormat(c) {
    c = String(c || '');
    if (/^av01.1./.test(c)) return 'I444';
    var m = /^vp09.(dd)./.exec(c);
    if (m) return m[1] === '01' ? 'I444' : m[1] === '02' ? 'I420P10' : m[1] === '03' ? 'I444P10' : null;
    return null;
}
function rawDecoderWrap(native, dcfg) {
    return {
        decode: function (chunk) {
            var n = chunk.byteLength;
            if (n >= 12) {
                var src = new Uint8Array(n);
                chunk.copyTo(src);
                if (src[0] === RAW_MAGIC[0] && src[1] === RAW_MAGIC[1] && src[2] === RAW_MAGIC[2] && src[3] === RAW_MAGIC[3]) {
                    var dv = new DataView(src.buffer), w = dv.getUint32(4, true), h = dv.getUint32(8, true), cl = dv.getUint32(12, true);
                    var cs = null;
                    try { cs = JSON.parse(new TextDecoder().decode(src.subarray(16, 16 + cl))); } catch (e) { cs = null; }
                    var px = src.subarray(16 + cl, 16 + cl + w * h * 4);
                    var init = { format: 'RGBX', codedWidth: w, codedHeight: h, timestamp: chunk.timestamp };
                    if (chunk.duration !== null) init.duration = chunk.duration;
                    if (dcfg && dcfg.colorSpace && typeof dcfg.colorSpace === 'object' && dcfg.colorSpace.matrix) init.colorSpace = dcfg.colorSpace;
                    else if (cs && cs.matrix) init.colorSpace = cs;
                    /* (the profile's pixel format: 4:4:4 and 10-bit ones as planes, G B R as Y U V under an rgb matrix) */
                    var of = rawOutFormat(dcfg && dcfg.codec);
                    if (of && init.colorSpace && init.colorSpace.matrix === 'rgb' && init.colorSpace.fullRange) {
                        var hi = /P10$/.test(of), sub = /^I420/.test(of), bpp = hi ? 2 : 1, mx = hi ? 1023 : 255;
                        var cw = sub ? (w + 1) >> 1 : w, ch = sub ? (h + 1) >> 1 : h;
                        var buf = new Uint8Array((w * h + 2 * cw * ch) * bpp), Yo = 0, Uo = w * h * bpp, Vo = Uo + cw * ch * bpp;
                        var put = function (o, v) { v = Math.round(v * mx / 255); if (hi) { buf[o] = v & 255; buf[o + 1] = v >> 8; } else buf[o] = v; };
                        for (var yy = 0; yy < h; yy++) for (var xx = 0; xx < w; xx++) put(Yo + (yy * w + xx) * bpp, px[(yy * w + xx) * 4 + 1]);
                        for (var cy = 0; cy < ch; cy++) for (var cx = 0; cx < cw; cx++) {
                            var sxp = sub ? cx * 2 : cx, syp = sub ? cy * 2 : cy, pi = (syp * w + sxp) * 4;
                            put(Uo + (cy * cw + cx) * bpp, px[pi + 2]);
                            put(Vo + (cy * cw + cx) * bpp, px[pi]);
                        }
                        init.format = of;
                        return [new global.VideoFrame(buf, init)];
                    }
                    return [new global.VideoFrame(px, init)];
                }
            }
            if (!native) throw DE('EncodingError', 'Decoding failed.');
            return native.decode(chunk);
        },
        flush: function () { return native && native.flush ? native.flush() : []; },
        close: function () { if (native && native.close) native.close(); }
    };
}
/* (audio the same way: a chunk "CYBA" + rate, channels, frames + the samples as f32 interleaved; Opus and AAC
 * configurations this side of what the codecs allow) */
var RAW_AUDIO = [0x43, 0x59, 0x42, 0x41];
function rawAudioOk(config) {
    var c = String(config.codec), r = Number(config.sampleRate), ch = Number(config.numberOfChannels);
    if (!(ch >= 1 && ch <= 8) || !(r > 0)) return false;
    if (c === 'opus') return r >= 3000 && r <= 384000 && ch <= 2;
    if (/^mp4a\.40\.(2|5|29)$/.test(c)) return [8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000, 88200, 96000].indexOf(r) >= 0;
    return false;
}
function rawAudioEncoder(config) {
    var sent = false;
    return {
        decode: function (data) {
            var frames = data.numberOfFrames, ch = data.numberOfChannels, rate = data.sampleRate;
            /* (audio unlike the configuration: an encoding error, as the codec would give) */
            if (rate !== Number(config.sampleRate) || ch !== Number(config.numberOfChannels)) throw DE('EncodingError', 'The audio does not match the encoder configuration.');
            var planes = [];
            for (var c = 0; c < ch; c++) { var plane = new Float32Array(frames); data.copyTo(plane, { planeIndex: c, format: 'f32-planar' }); planes.push(plane); }
            /* (the codec's frame size: Opus 20 ms, AAC 1024 samples; a chunk each) */
            var block = String(config.codec) === 'opus' ? Math.max(1, Math.round(rate / 50)) : 1024;
            var results = [];
            for (var at = 0; at < frames; at += block) {
                var nf = Math.min(block, frames - at);
                var out = new Uint8Array(16 + nf * ch * 4), dv = new DataView(out.buffer);
                out.set(RAW_AUDIO, 0);
                dv.setUint32(4, rate, true); dv.setUint32(8, ch, true); dv.setUint32(12, nf, true);
                var f = new Float32Array(out.buffer, 16, nf * ch);
                for (var c2 = 0; c2 < ch; c2++) for (var i = 0; i < nf; i++) f[i * ch + c2] = planes[c2][at + i];
                var chunk = new global.EncodedAudioChunk({ type: 'key', timestamp: data.timestamp + Math.round(at * 1e6 / rate), duration: Math.max(1, Math.round(nf * 1e6 / rate)), data: out });
                results.push(audioMeta(chunk, rate, ch));
            }
            return results;
        }
    };
    function audioMeta(chunk, rate, ch) {
            var meta = {};
            if (!sent) {
                sent = true;
                meta.decoderConfig = { codec: String(config.codec), sampleRate: rate, numberOfChannels: ch };
                /* (AAC: its AudioSpecificConfig, the object type, sampling frequency index and channel configuration) */
                var am = /^mp4a\.40\.(\d+)$/.exec(String(config.codec));
                if (am) {
                    var fi = [96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350].indexOf(rate), ot = +am[1] === 29 || +am[1] === 5 ? 2 : +am[1];
                    if (fi < 0) fi = 15;
                    var asc = new Uint8Array(2);
                    asc[0] = (ot << 3) | (fi >> 1); asc[1] = ((fi & 1) << 7) | ((ch & 15) << 3);
                    meta.decoderConfig.description = asc.buffer;
                }
                /* (Opus: its OpusHead, RFC 7845 5.1) */
                if (String(config.codec) === 'opus') {
                    var oh = new Uint8Array(19), od = new DataView(oh.buffer);
                    oh.set([0x4f, 0x70, 0x75, 0x73, 0x48, 0x65, 0x61, 0x64], 0);
                    oh[8] = 1; oh[9] = ch; od.setUint16(10, 312, true); od.setUint32(12, rate, true);
                    meta.decoderConfig.description = oh.buffer;
                }
            }
            return { __args: [chunk, meta] };
    }
}
function rawAudioDecoderWrap(native) {
    return {
        decode: function (chunk) {
            var n = chunk.byteLength;
            if (n >= 16) {
                var src = new Uint8Array(n);
                chunk.copyTo(src);
                if (src[0] === RAW_AUDIO[0] && src[1] === RAW_AUDIO[1] && src[2] === RAW_AUDIO[2] && src[3] === RAW_AUDIO[3]) {
                    var dv = new DataView(src.buffer), rate = dv.getUint32(4, true), ch = dv.getUint32(8, true), frames = dv.getUint32(12, true);
                    return [new global.AudioData({ format: 'f32', sampleRate: rate, numberOfFrames: frames, numberOfChannels: ch, timestamp: chunk.timestamp, data: src.slice(16, 16 + frames * ch * 4) })];
                }
            }
            if (!native) throw DE('EncodingError', 'Decoding failed.');
            return native.decode(chunk);
        },
        flush: function () { return native && native.flush ? native.flush() : []; },
        close: function () { if (native && native.close) native.close(); }
    };
}
/* (a codec the configuration names, made: null when there is none for it) */
function makeCodec(name, config) {
    if (name === 'AudioEncoder') return config && rawAudioOk(config) ? rawAudioEncoder(config) : null;
    if (name === 'AudioDecoder' && config && !PCM_DEC[config.codec] && rawAudioOk(config)) {
        var natA = nativeSupported(name, config) ? nativeCodec(name, config) : null;
        return rawAudioDecoderWrap(natA);
    }
    if (!config) return null;
    if (name === 'VideoEncoder') return rawEncoderOk(config) ? rawEncoder(config) : null;
    if (name === 'VideoDecoder') {
        var nat = nativeSupported(name, config) ? nativeCodec(name, config) : null;
        return nat || rawVideoCodec(config.codec) ? rawDecoderWrap(nat, config) : null;
    }
    if (nativeSupported(name, config)) return nativeCodec(name, config);
    if (name !== 'AudioDecoder') return null;
    var P = PCM_DEC[config.codec];
    if (!P) return null;
    var chans = config.numberOfChannels, rate = config.sampleRate;
    return {
        decode: function (chunk) {
            var n = chunk.byteLength, src = new Uint8Array(n);
            chunk.copyTo(src);
            var frames = Math.floor(n / P.bps / chans);
            if (!frames) return [];
            var out = new Uint8Array(frames * chans * P.ob), sv = new DataView(src.buffer), dv = new DataView(out.buffer);
            for (var k = 0; k < frames * chans; k++) P.write(dv, k * P.ob, P.read(sv, k * P.bps));
            return [new global.AudioData({ format: P.out, sampleRate: rate, numberOfFrames: frames, numberOfChannels: chans, timestamp: chunk.timestamp, data: out })];
        }
    };
}
/* (a configuration as isConfigSupported reports it: only the members of its dictionary) */
var CONFIG_KEYS = { AudioDecoder: ["codec", "sampleRate", "numberOfChannels", "description"],
                    VideoDecoder: ["codec", "description", "codedWidth", "codedHeight", "displayAspectWidth", "displayAspectHeight", "colorSpace",
                                   "hardwareAcceleration", "optimizeForLatency", "rotation", "flip"] };
function codecSupported(name, config) {
    if (nativeSupported(name, config)) return true;
    if (name === 'VideoEncoder' && config && rawEncoderOk(config)) return true;
    if (name === 'AudioEncoder' && config && rawAudioOk(config)) return true;
    if (name === 'VideoDecoder' && config && rawVideoCodec(config.codec)) return true;
    return !!(name === 'AudioDecoder' && config && PCM_DEC[config.codec] && config.numberOfChannels > 0 && config.sampleRate > 0);
}
function codecClass(name, kind) {
    var ST = new WeakMap();
    var initName = kind === 'decoder' ? (name === 'VideoDecoder' ? 'VideoDecoderInit' : 'AudioDecoderInit') : (name === 'VideoEncoder' ? 'VideoEncoderInit' : 'AudioEncoderInit');
    function C(init) {
        if (!new.target) throw TE("Failed to construct '" + name + "': Please use the 'new' operator.");
        need(arguments, 1, "construct '" + name + "'");
        if (!isObj(init)) throw TE("Failed to construct '" + name + "': The provided value is not of type '" + initName + "'.");
        if (typeof init.output !== 'function') throw TE("Failed to construct '" + name + "': Failed to read the 'output' property from '" + initName + "': The provided value is not a function.");
        if (typeof init.error !== 'function') throw TE("Failed to construct '" + name + "': Failed to read the 'error' property from '" + initName + "': The provided value is not a function.");
        var self = global.EventTarget ? Reflect.construct(global.EventTarget, [], new.target) : this;
        ST.set(self, { state: 'unconfigured', output: init.output, error: init.error, ondequeue: null });
        return self;
    }
    function st(o) { var s = ST.get(o); if (!s) throw TE('Illegal invocation'); return s; }
    if (global.EventTarget) { C.prototype = Object.create(global.EventTarget.prototype, { constructor: { value: C, writable: true, configurable: true } }); Object.setPrototypeOf(C, global.EventTarget); }
    Object.defineProperty(C, 'name', { value: name });
    var queueName = kind === 'decoder' ? 'decodeQueueSize' : 'encodeQueueSize';
    var g = { state: function () { return st(this).state; } };
    g[queueName] = function () { return st(this).size || 0; };
    getters(C.prototype, g);
    var ogd = { get: function () { return st(this).ondequeue; }, set: function (f) { st(this).ondequeue = typeof f === 'function' ? f : null; } };
    Object.defineProperty(ogd.get, 'name', { value: 'get ondequeue' });
    Object.defineProperty(ogd.set, 'name', { value: 'set ondequeue' });
    Object.defineProperty(C.prototype, 'ondequeue', { configurable: true, enumerable: true, get: ogd.get, set: ogd.set });
    /* (WebCodecs "close ... with exception": the error callback, then the pending flushes rejected with it) */
    function dropCodec(s) { if (s.codec && typeof s.codec.close === 'function') { try { s.codec.close(); } catch (e) { } } s.codec = null; }
    function closeWith(o, err) {
        var s = st(o);
        if (s.state === 'closed') return;
        s.state = 'closed';
        dropCodec(s);
        var pend = s.flushes || [];
        s.flushes = [];
        if (err && err.name !== 'AbortError') { try { s.error.call(null, err); } catch (e) { if (global.reportError) global.reportError(e); } }
        pend.forEach(function (rej) { rej(err || DE('AbortError', 'The codec was closed.')); });
    }
    function rejectFlushes(s, err) { var pend = s.flushes || []; s.flushes = []; pend.forEach(function (rej) { rej(err); }); }
    var m = {
        configure: function (config) {
            var s = st(this);
            if (s.state === 'closed') throw DE('InvalidStateError', "Failed to execute 'configure' on '" + name + "': Cannot call 'configure' on a closed codec.");
            validConfig(name, config, "Failed to execute 'configure' on '" + name + "'");
            s.state = 'configured';
            var self = this;
            dropCodec(s);
            s.codec = makeCodec(name, config);
            s.keyNeeded = true;
            s.queue = s.queue || [];
            s.size = s.size || 0;
            /* (no codec here: the configuration's control message closes it, as a task's work) */
            if (!s.codec) Promise.resolve().then(function () { closeWith(self, DE('NotSupportedError', 'Unsupported configuration.')); });
        },
        reset: function () {
            var s = st(this);
            if (s.state === 'closed') throw DE('InvalidStateError', "Failed to execute 'reset' on '" + name + "': Cannot call 'reset' on a closed codec.");
            s.state = 'unconfigured';
            dropCodec(s);
            if (s.size) { s.size = 0; }
            s.queue = [];
            s.gen = (s.gen || 0) + 1;
            rejectFlushes(s, DE('AbortError', 'The codec was reset.'));
        },
        close: function () {
            var s = st(this);
            if (s.state === 'closed') throw DE('InvalidStateError', "Failed to execute 'close' on '" + name + "': Cannot call 'close' on a closed codec.");
            s.state = 'closed';
            dropCodec(s); s.queue = []; s.size = 0; s.gen = (s.gen || 0) + 1;
            rejectFlushes(s, DE('AbortError', 'The codec was closed.'));
        },
        flush: function () {
            var s;
            try { s = st(this); } catch (e) { return Promise.reject(e); }
            if (s.state !== 'configured') return Promise.reject(DE('InvalidStateError', "Failed to execute 'flush' on '" + name + "': Cannot call 'flush' on " + (s.state === 'closed' ? 'a closed' : 'an unconfigured') + ' codec.'));
            if (s.codec) {
                /* (after the work queued: every decode done, then the promise; the next must be a key chunk) */
                s.keyNeeded = true;
                var gen0 = s.gen || 0, self_ = this;
                return new Promise(function (res, rej) {
                    (s.flushes = s.flushes || []).push(rej);
                    var step = function () {
                        if ((s.gen || 0) !== gen0 || s.state !== 'configured') return;
                        if (s.size > 0 || s.busy || s.dqPending) { global.setTimeout(step, 0); return; }
                        if (s.codec && typeof s.codec.flush === 'function') {
                            var fo;
                            try { fo = s.codec.flush(); } catch (e) { closeWith(self_, DE('EncodingError', 'Decoding failed.')); return; }
                            for (var q = 0; q < fo.length; q++) {
                                if (s.state !== 'configured' || (s.gen || 0) !== gen0) return;
                                try { s.output.call(null, fo[q]); } catch (e) { if (global.reportError) global.reportError(e); }
                            }
                            if (s.state !== 'configured' || (s.gen || 0) !== gen0) return;
                        }
                        var i = s.flushes.indexOf(rej);
                        if (i >= 0) s.flushes.splice(i, 1);
                        res(undefined);
                    };
                    global.setTimeout(step, 0);
                });
            }
            return new Promise(function (res, rej) { (s.flushes = s.flushes || []).push(rej); });
        }
    };
    m[kind === 'decoder' ? 'decode' : 'encode'] = function (x) {
        var s = st(this);
        if (s.state !== 'configured') throw DE('InvalidStateError', "Failed to execute '" + (kind === 'decoder' ? 'decode' : 'encode') + "' on '" + name + "': Cannot call it on " + (s.state === 'closed' ? 'a closed' : 'an unconfigured') + ' codec.');
        if (!s.codec) return;
        if (kind === 'decoder') {
            if (s.keyNeeded && x && x.type !== 'key') throw DE('DataError', "Failed to execute 'decode' on '" + name + "': A key frame is required after configure() or flush().");
            s.keyNeeded = false;
        }
        /* (what an encoder is given: a clone, made now, the page free to close its own, WebCodecs encode() step 3) */
        if (kind !== 'decoder' && x && typeof x.clone === 'function') x = x.clone();
        /* (a control message: run in a task, the queue size down then a dequeue event, the outputs) */
        /* (an encoder's frame: encoded by the configuration it was given under, a later configure() notwithstanding) */
        var self = this, gen = s.gen || 0, bound = kind === 'decoder' ? null : s.codec;
        s.size++;
        /* (control messages in order: one FIFO a codec, one message a task) */
        (s.fifo = s.fifo || []).push(function () {
            if ((s.gen || 0) !== gen || s.state !== 'configured' || !s.codec) return;
            s.size--;
            if (!s.dqPending) {
                s.dqPending = true;
                global.setTimeout(function () {
                    s.dqPending = false;
                    if ((s.gen || 0) !== gen) return;
                    var ev = new global.Event('dequeue');
                    try { self.dispatchEvent(ev); } catch (e) { }
                    /* (ondequeue: an event handler, called by the dispatch) */
                }, 0);
            }
            var outs;
            s.busy = true;
            try { outs = (bound || s.codec).decode(x); }
            catch (e) { s.busy = false; closeWith(self, DE('EncodingError', (kind === 'decoder' ? 'Decoding' : 'Encoding') + ' failed.' + (e && e.message ? ' ' + e.message : ''))); return; }
            s.busy = false;
            outs.forEach(function (o) { if (s.state === 'configured' && (s.gen || 0) === gen) { try { if (o && o.__args) s.output.apply(null, o.__args); else s.output.call(null, o); } catch (e) { if (global.reportError) global.reportError(e); } } });
        });
        if (!s.fifoRun) {
            s.fifoRun = true;
            global.setTimeout(function runFifo() {
                var fn = s.fifo.shift();
                if (fn) { try { fn(); } catch (e) { if (global.reportError) global.reportError(e); } }
                if (s.fifo.length) global.setTimeout(runFifo, 0); else s.fifoRun = false;
            }, 0);
        }
    };
    methods(C.prototype, m);
    var isc = function isConfigSupported(config) {
        try { validConfig(name, config, "Failed to execute 'isConfigSupported' on '" + name + "'"); }
        catch (e) { return Promise.reject(e); }
        var cc = cloneConfig(config);
        if (CONFIG_KEYS[name]) Object.keys(cc).forEach(function (k) { if (CONFIG_KEYS[name].indexOf(k) < 0) delete cc[k]; });
        /* (a VideoColorSpaceInit as parsed: its four members, null the ones not given) */
        if (cc.colorSpace && typeof cc.colorSpace === 'object') { var cs0 = cc.colorSpace; cc.colorSpace = { primaries: cs0.primaries === undefined ? null : cs0.primaries, transfer: cs0.transfer === undefined ? null : cs0.transfer, matrix: cs0.matrix === undefined ? null : cs0.matrix, fullRange: cs0.fullRange === undefined ? null : cs0.fullRange }; }
        return Promise.resolve({ supported: codecSupported(name, config), config: cc });
    };
    Object.defineProperty(C, 'isConfigSupported', { value: isc, writable: true, enumerable: true, configurable: true });
    tag(C, name);
    expose(name, C);
}
function cloneConfig(c) {
    var o = {};
    Object.keys(c).forEach(function (k) {
        var v = c[k];
        if (v === undefined) return;
        if (ArrayBuffer.isView(v) || v instanceof ArrayBuffer) o[k] = viewOf(v, 'config').slice();
        else if (isObj(v) && !Array.isArray(v)) o[k] = cloneConfig(v);
        else o[k] = v;
    });
    return o;
}
/* (WebCodecs' "check if a ... config is a valid ..." algorithms: TypeError when not) */
function validConfig(name, c, what) {
    if (!isObj(c)) throw TE(what + ': config is not an object.');
    if (c.codec === undefined) throw TE(what + ": Failed to read the 'codec' property: Required member is undefined.");
    var codec = String(c.codec).replace(/^\s+|\s+$/g, '');
    if (!codec) throw TE(what + ': Invalid codec; codec is required.');
    function posInt(k, required) {
        if (c[k] === undefined) { if (required) throw TE(what + ": Failed to read the '" + k + "' property: Required member is undefined."); return; }
        var v = enforceRange(c[k], 32, false, k);
        if (!v) throw TE(what + ': ' + k + ' must be greater than zero.');
    }
    if (name === 'VideoDecoder') {
        posInt('codedWidth'); posInt('codedHeight');
        if ((c.codedWidth === undefined) !== (c.codedHeight === undefined)) throw TE(what + ': codedWidth and codedHeight go together.');
        posInt('displayAspectWidth'); posInt('displayAspectHeight');
        if ((c.displayAspectWidth === undefined) !== (c.displayAspectHeight === undefined)) throw TE(what + ': displayAspectWidth and displayAspectHeight go together.');
        if (c.description !== undefined && !(ArrayBuffer.isView(c.description) || c.description instanceof ArrayBuffer)) throw TE(what + ': description is not a BufferSource.');
        if (c.description !== undefined) { var dv = viewOf(c.description, 'description'); if (dv.buffer && dv.buffer.byteLength === 0 && c.description.byteLength === undefined) throw TE(what + ': description is detached.'); }
    } else if (name === 'VideoEncoder') {
        posInt('width', true); posInt('height', true);
        posInt('displayWidth'); posInt('displayHeight');
        if (c.bitrate !== undefined && !enforceRange(c.bitrate, 53, false, 'bitrate')) throw TE(what + ': bitrate must be greater than zero.');
        if ((c.displayWidth === undefined) !== (c.displayHeight === undefined)) throw TE(what + ': displayWidth and displayHeight go together.');
        if (c.bitrate !== undefined) enforceRange(c.bitrate, 53, false, 'bitrate');
        if (c.framerate !== undefined && !(Number(c.framerate) > 0)) throw TE(what + ': framerate must be positive.');
        if (c.bitrateMode !== undefined) enumOf(c.bitrateMode, ['constant', 'variable', 'quantizer'], 'bitrateMode');
        if (c.latencyMode !== undefined) enumOf(c.latencyMode, ['quality', 'realtime'], 'latencyMode');
        if (c.alpha !== undefined) enumOf(c.alpha, ['keep', 'discard'], 'alpha');
        if (c.hardwareAcceleration !== undefined) enumOf(c.hardwareAcceleration, ['no-preference', 'prefer-hardware', 'prefer-software'], 'hardwareAcceleration');
    } else {
        if (c.sampleRate === undefined) throw TE(what + ": Failed to read the 'sampleRate' property: Required member is undefined.");
        if (c.numberOfChannels === undefined) throw TE(what + ": Failed to read the 'numberOfChannels' property: Required member is undefined.");
        var sr = enforceRange(c.sampleRate, 32, false, 'sampleRate'), nc = enforceRange(c.numberOfChannels, 32, false, 'numberOfChannels');
        if (!sr) throw TE(what + ': sampleRate must be greater than zero.');
        if (!nc) throw TE(what + ': numberOfChannels must be greater than zero.');
        if (name === 'AudioEncoder') {
            if (c.bitrate !== undefined) {
                var br = enforceRange(c.bitrate, 53, false, 'bitrate');
                if (!br) throw TE(what + ': bitrate must be greater than zero.');
                if (codec === 'opus' && (br < 6000 || br > 510000)) throw TE(what + ': the bitrate is out of Opus\'s range.');
            }
            if (c.bitrateMode !== undefined) enumOf(c.bitrateMode, ['constant', 'variable'], 'bitrateMode');
            if (codec === 'opus' && c.opus !== undefined && c.opus !== null) {
                var op = c.opus;
                if (op.complexity !== undefined && enforceRange(op.complexity, 32, false, 'complexity') > 10) throw TE(what + ': Opus complexity is above 10.');
                if (op.packetlossperc !== undefined && enforceRange(op.packetlossperc, 32, false, 'packetlossperc') > 100) throw TE(what + ': Opus packetlossperc is above 100.');
                if (op.frameDuration !== undefined) {
                    var fd = enforceRange(op.frameDuration, 53, false, 'frameDuration');
                    if ([2500, 5000, 10000, 20000, 40000, 60000, 80000, 100000, 120000].indexOf(fd) < 0) throw TE(what + ': the Opus frameDuration is not one Opus has.');
                }
                if (op.format !== undefined) enumOf(op.format, ['opus', 'ogg'], 'format');
                if (op.signal !== undefined) enumOf(op.signal, ['auto', 'music', 'voice'], 'signal');
                if (op.application !== undefined) enumOf(op.application, ['voip', 'audio', 'lowdelay'], 'application');
            }
            if (c.aac !== undefined && c.aac !== null && c.aac.format !== undefined) enumOf(c.aac.format, ['aac', 'adts'], 'format');
        }
        if (c.description !== undefined && !(ArrayBuffer.isView(c.description) || c.description instanceof ArrayBuffer)) throw TE(what + ': description is not a BufferSource.');
    }
}
/* ================================================================ ImageDecoder (still images, through createImageBitmap) */
var DECODABLE = ['image/png', 'image/jpeg', 'image/gif', 'image/webp', 'image/avif', 'image/bmp', 'image/x-icon', 'image/vnd.microsoft.icon'];
var ID = new WeakMap(), ITS = new WeakMap(), ITL = new WeakMap();
function ImageTrack() { throw TE("Failed to construct 'ImageTrack': Illegal constructor"); }
getters(ImageTrack.prototype, {
    animated: function () { var s = ITS.get(this); if (!s) throw TE('Illegal invocation'); return s.animated; },
    frameCount: function () { var s = ITS.get(this); if (!s) throw TE('Illegal invocation'); return s.frameCount; },
    repetitionCount: function () { var s = ITS.get(this); if (!s) throw TE('Illegal invocation'); return s.repetitionCount; }
});
(function () {
    var sg = { get: function () { var s = ITS.get(this); if (!s) throw TE('Illegal invocation'); return s.selected; },
               set: function (v) { var s = ITS.get(this); if (!s) throw TE('Illegal invocation'); s.selected = !!v; } };
    Object.defineProperty(sg.get, 'name', { value: 'get selected' });
    Object.defineProperty(sg.set, 'name', { value: 'set selected' });
    Object.defineProperty(ImageTrack.prototype, 'selected', { get: sg.get, set: sg.set, enumerable: true, configurable: true });
})();
tag(ImageTrack, 'ImageTrack');
expose('ImageTrack', ImageTrack);
function ImageTrackList() { throw TE("Failed to construct 'ImageTrackList': Illegal constructor"); }
function itl(o) { var s = ITL.get(o); if (!s) throw TE('Illegal invocation'); return s; }
getters(ImageTrackList.prototype, {
    ready: function () { return itl(this).ready; },
    length: function () { return itl(this).tracks.length; },
    selectedIndex: function () { var s = itl(this); for (var i = 0; i < s.tracks.length; i++) if (ITS.get(s.tracks[i]).selected) return i; return -1; },
    selectedTrack: function () { var s = itl(this); for (var i = 0; i < s.tracks.length; i++) if (ITS.get(s.tracks[i]).selected) return s.tracks[i]; return null; }
});
tag(ImageTrackList, 'ImageTrackList');
expose('ImageTrackList', ImageTrackList);
var INDEX_RE = /^(0|[1-9]\d*)$/;
function makeTrackList(st) {
    var target = Object.create(ImageTrackList.prototype);
    ITL.set(target, st);
    var px = new Proxy(target, {
        get: function (t, p, r) { if (typeof p === 'string' && INDEX_RE.test(p)) return st.tracks[+p]; return Reflect.get(t, p, r === px ? t : r); },
        has: function (t, p) { if (typeof p === 'string' && INDEX_RE.test(p)) return +p < st.tracks.length; return Reflect.has(t, p); }
    });
    ITL.set(px, st);
    return px;
}
function mimeEssence(t) { return String(t).split(';')[0].trim().toLowerCase(); }
var MIME_RE = /^[!#$%&'*+.^_`|~0-9a-z-]+\/[!#$%&'*+.^_`|~0-9a-z-]+$/;
function ImageDecoder(init) {
    if (!new.target) throw TE("Failed to construct 'ImageDecoder': Please use the 'new' operator.");
    need(arguments, 1, "construct 'ImageDecoder'");
    if (!isObj(init)) throw TE("Failed to construct 'ImageDecoder': The provided value is not of type 'ImageDecoderInit'.");
    if (init.type === undefined) throw TE("Failed to construct 'ImageDecoder': Failed to read the 'type' property from 'ImageDecoderInit': Required member is undefined.");
    if (init.data === undefined) throw TE("Failed to construct 'ImageDecoder': Failed to read the 'data' property from 'ImageDecoderInit': Required member is undefined.");
    var type = String(init.type);
    if (!MIME_RE.test(mimeEssence(type))) throw TE("Failed to construct 'ImageDecoder': Invalid type.");
    if (init.colorSpaceConversion !== undefined) enumOf(init.colorSpaceConversion, ['none', 'default'], 'colorSpaceConversion');
    if ((init.desiredWidth === undefined) !== (init.desiredHeight === undefined)) throw TE("Failed to construct 'ImageDecoder': desiredWidth and desiredHeight go together.");
    var st = { type: type, complete: false, closed: false, bytes: null, tracks: [] };
    var res;
    st.completed = new Promise(function (r, j) { res = { r: r, j: j }; });
    st.completed.catch(function () { });
    var trackRes;
    var tl = { tracks: st.tracks };
    tl.ready = new Promise(function (r, j) { trackRes = { r: r, j: j }; });
    tl.ready.catch(function () { });
    st.trackList = makeTrackList(tl);
    function got(bytes) {
        st.bytes = bytes;
        st.complete = true;
        res.r();
        if (DECODABLE.indexOf(mimeEssence(type)) < 0) {
            st.unsupported = DE('NotSupportedError', 'Unsupported image type.');
            trackRes.j(st.unsupported);
            return;
        }
        var t = Object.create(ImageTrack.prototype);
        ITS.set(t, { animated: false, frameCount: 1, repetitionCount: 0, selected: true });
        st.tracks.push(t);
        trackRes.r();
    }
    if (typeof global.ReadableStream === 'function' && init.data instanceof global.ReadableStream) {
        var reader = init.data.getReader(), chunks = [];
        var pump = function () {
            return reader.read().then(function (r) {
                if (r.done) {
                    var n = 0;
                    chunks.forEach(function (c) { n += c.byteLength; });
                    var all = new Uint8Array(n), o = 0;
                    chunks.forEach(function (c) { all.set(c, o); o += c.byteLength; });
                    got(all);
                    return;
                }
                chunks.push(viewOf(r.value, "construct 'ImageDecoder'").slice());
                return pump();
            });
        };
        pump().catch(function (e) { res.j(e); trackRes.j(e); });
    } else {
        got(viewOf(init.data, "construct 'ImageDecoder'").slice());
    }
    ID.set(this, st);
}
function idst(o) { var s = ID.get(o); if (!s) throw TE('Illegal invocation'); return s; }
getters(ImageDecoder.prototype, {
    type: function () { return idst(this).type; },
    complete: function () { return idst(this).complete; },
    completed: function () { return idst(this).completed; },
    tracks: function () { return idst(this).trackList; }
});
methods(ImageDecoder.prototype, {
    decode: function (options) {
        var s;
        try { s = idst(this); } catch (e) { return Promise.reject(e); }
        if (s.closed) return Promise.reject(DE('InvalidStateError', 'The ImageDecoder is closed.'));
        var o = isObj(options) ? options : {};
        var fi = o.frameIndex === undefined ? 0 : toU32(o.frameIndex);
        return s.completed.then(function () {
            if (s.unsupported) throw s.unsupported;
            if (fi >= 1) throw new RangeError('The frame index is out of range.');
            if (typeof global.createImageBitmap !== 'function') throw DE('NotSupportedError', 'No image decoding here.');
            return global.createImageBitmap(new global.Blob([s.bytes], { type: mimeEssence(s.type) })).then(null, function () {
                throw DE('EncodingError', 'The image could not be decoded.');
            });
        }).then(function (bm) {
            if (s.closed) throw DE('AbortError', 'The ImageDecoder was closed.');
            return { image: new VideoFrame(bm, { timestamp: 0 }), complete: true };
        });
    },
    reset: function () { idst(this); },
    close: function () { idst(this).closed = true; }
});
Object.defineProperty(ImageDecoder, 'isTypeSupported', { value: function isTypeSupported(type) {
    if (arguments.length < 1) return Promise.reject(TE("Failed to execute 'isTypeSupported' on 'ImageDecoder': 1 argument required, but only 0 present."));
    return Promise.resolve(DECODABLE.indexOf(mimeEssence(type)) >= 0);
}, writable: true, enumerable: true, configurable: true });
tag(ImageDecoder, 'ImageDecoder');
expose('ImageDecoder', ImageDecoder);
codecClass('VideoDecoder', 'decoder');
codecClass('VideoEncoder', 'encoder');
codecClass('AudioDecoder', 'decoder');
codecClass('AudioEncoder', 'encoder');
})
