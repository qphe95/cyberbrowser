/*
 * compression.js - the Compression Standard (https://compression.spec.whatwg.org/):
 * CompressionStream and DecompressionStream for "deflate" (zlib, RFC 1950),
 * "deflate-raw" (RFC 1951) and "gzip" (RFC 1952).  The compressor is LZ77
 * with the fixed Huffman codes; the decompressor a whole inflater, fed as
 * chunks come, its output given as soon as the stream it reads has ended.
 * Installed in each realm by platform_api_install (browser/platform_api.c),
 * as fn(global, window).
 */
(function (global, win) {
'use strict';
if (typeof global.TransformStream !== 'function') return;
function TE(m) { return new TypeError(m); }
/* (the encoder below in C, platform_api.c; the same bytes) */
var nativeDeflate = typeof global.__cyberDeflateEncode === 'function' ? global.__cyberDeflateEncode : null;

/* ---- checksums ---- */
var CRC = (function () {
    var t = new Int32Array(256);
    for (var n = 0; n < 256; n++) { var c = n; for (var k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320 ^ (c >>> 1) : c >>> 1; t[n] = c; }
    return t;
})();
function crc32(crc, b) { crc = ~crc; for (var i = 0; i < b.length; i++) crc = CRC[(crc ^ b[i]) & 0xff] ^ (crc >>> 8); return ~crc >>> 0; }
function adler32(a, b) {
    var s1 = a & 0xffff, s2 = a >>> 16;
    for (var i = 0; i < b.length;) {
        var n = Math.min(3800, b.length - i);
        for (; n > 0; n--, i++) { s1 += b[i]; s2 += s1; }
        s1 %= 65521; s2 %= 65521;
    }
    return ((s2 << 16) | s1) >>> 0;
}

/* ---- deflate: LZ77 + fixed Huffman ---- */
var LEN_BASE = [3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258];
var LEN_EXTRA = [0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0];
var DIST_BASE = [1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577];
var DIST_EXTRA = [0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13];
function BitWriter() { this.out = []; this.buf = 0; this.n = 0; }
BitWriter.prototype.bits = function (v, n) {
    this.buf |= v << this.n;
    this.n += n;
    while (this.n >= 8) { this.out.push(this.buf & 0xff); this.buf >>>= 8; this.n -= 8; }
};
BitWriter.prototype.rev = function (code, len) {
    var r = 0;
    for (var i = 0; i < len; i++) { r = (r << 1) | (code & 1); code >>= 1; }
    this.bits(r, len);
};
BitWriter.prototype.finish = function () { if (this.n > 0) this.out.push(this.buf & 0xff); this.buf = 0; this.n = 0; return new Uint8Array(this.out); };
function fixedLit(w, sym) {
    if (sym < 144) w.rev(0x30 + sym, 8);
    else if (sym < 256) w.rev(0x190 + sym - 144, 9);
    else if (sym < 280) w.rev(sym - 256, 7);
    else w.rev(0xC0 + sym - 280, 8);
}
function deflateRaw(data) {
    var w = new BitWriter();
    w.bits(1, 1);   /* BFINAL */
    w.bits(1, 2);   /* BTYPE fixed */
    var n = data.length, HASH = 1 << 15, head = new Int32Array(HASH).fill(-1), prev = new Int32Array(Math.max(n, 1));
    var hash = function (i) { return ((data[i] << 10) ^ (data[i + 1] << 5) ^ data[i + 2]) & (HASH - 1); };
    var i = 0;
    while (i < n) {
        var bestLen = 0, bestDist = 0;
        if (i + 2 < n) {
            var h = hash(i), j = head[h], chain = 64;
            while (j >= 0 && i - j <= 32768 && chain-- > 0) {
                var l = 0, max = Math.min(258, n - i);
                while (l < max && data[j + l] === data[i + l]) l++;
                if (l > bestLen) { bestLen = l; bestDist = i - j; if (l === max) break; }
                j = prev[j];
            }
            prev[i] = head[h];
            head[h] = i;
        }
        if (bestLen >= 3) {
            var li = 0;
            while (li < 28 && LEN_BASE[li + 1] <= bestLen) li++;
            fixedLit(w, 257 + li);
            if (LEN_EXTRA[li]) w.bits(bestLen - LEN_BASE[li], LEN_EXTRA[li]);
            var di = 0;
            while (di < 29 && DIST_BASE[di + 1] <= bestDist) di++;
            w.rev(di, 5);
            if (DIST_EXTRA[di]) w.bits(bestDist - DIST_BASE[di], DIST_EXTRA[di]);
            for (var k = 1; k < bestLen; k++) {
                var p = i + k;
                if (p + 2 < n) { var hh = hash(p); prev[p] = head[hh]; head[hh] = p; }
            }
            i += bestLen;
        } else {
            fixedLit(w, data[i]);
            i++;
        }
    }
    fixedLit(w, 256);
    return w.finish();
}

/* ---- inflate (RFC 1951): over the bytes so far; NEED when they end first ---- */
var NEED = {};
function Huff(lengths) {
    var max = 0, i;
    for (i = 0; i < lengths.length; i++) if (lengths[i] > max) max = lengths[i];
    this.count = new Uint16Array(max + 1);
    for (i = 0; i < lengths.length; i++) this.count[lengths[i]]++;
    this.count[0] = 0;
    var offs = new Uint16Array(max + 2);
    for (i = 1; i <= max; i++) offs[i + 1] = offs[i] + this.count[i];
    this.sym = new Uint16Array(lengths.length);
    for (i = 0; i < lengths.length; i++) if (lengths[i]) this.sym[offs[lengths[i]]++] = i;
    this.max = max;
    /* (an over-subscribed set is no code) */
    var left = 1;
    for (i = 1; i <= max; i++) { left <<= 1; left -= this.count[i]; if (left < 0) throw TE('Invalid Huffman code lengths'); }
}
function inflateRaw(data, start) {
    var pos = start, bit = 0, out = [], outLen = 0;
    var chunks = [];
    var cur = new Uint8Array(65536), cn = 0;
    var hist = [];
    var getBit = function () {
        if (pos >= data.length) throw NEED;
        var b = (data[pos] >> bit) & 1;
        if (++bit === 8) { bit = 0; pos++; }
        return b;
    };
    var getBits = function (n) { var v = 0; for (var i = 0; i < n; i++) v |= getBit() << i; return v; };
    var all = [];
    var emit = function (b) { all.push(b); };
    var decode = function (h) {
        var code = 0, first = 0, index = 0;
        for (var len = 1; len <= h.max; len++) {
            code |= getBit();
            var count = h.count[len];
            if (code - count < first) return h.sym[index + (code - first)];
            index += count;
            first += count;
            first <<= 1;
            code <<= 1;
        }
        throw TE('Invalid Huffman code');
    };
    var FIXED_L = null, FIXED_D = null;
    var last = 0;
    while (!last) {
        last = getBit();
        var type = getBits(2);
        if (type === 0) {
            if (bit) { bit = 0; pos++; }
            if (pos + 4 > data.length) throw NEED;
            var len = data[pos] | (data[pos + 1] << 8), nlen = data[pos + 2] | (data[pos + 3] << 8);
            if ((len ^ 0xffff) !== nlen) throw TE('Invalid stored block lengths');
            pos += 4;
            if (pos + len > data.length) throw NEED;
            for (var s = 0; s < len; s++) emit(data[pos + s]);
            pos += len;
        } else if (type === 1 || type === 2) {
            var lit, dist;
            if (type === 1) {
                if (!FIXED_L) {
                    var ll = new Uint8Array(288);
                    for (var a = 0; a < 144; a++) ll[a] = 8;
                    for (; a < 256; a++) ll[a] = 9;
                    for (; a < 280; a++) ll[a] = 7;
                    for (; a < 288; a++) ll[a] = 8;
                    FIXED_L = new Huff(ll);
                    var dl = new Uint8Array(30).fill(5);
                    FIXED_D = new Huff(dl);
                }
                lit = FIXED_L; dist = FIXED_D;
            } else {
                var hlit = getBits(5) + 257, hdist = getBits(5) + 1, hclen = getBits(4) + 4;
                if (hlit > 286 || hdist > 30) throw TE('Invalid dynamic block header');
                var ORDER = [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15];
                var cl = new Uint8Array(19);
                for (var q = 0; q < hclen; q++) cl[ORDER[q]] = getBits(3);
                var ch = new Huff(cl);
                var lens = new Uint8Array(hlit + hdist), idx = 0;
                while (idx < hlit + hdist) {
                    var sym = decode(ch);
                    if (sym < 16) lens[idx++] = sym;
                    else {
                        var rep = 0, val = 0;
                        if (sym === 16) { if (!idx) throw TE('Invalid repeat'); val = lens[idx - 1]; rep = 3 + getBits(2); }
                        else if (sym === 17) rep = 3 + getBits(3);
                        else rep = 11 + getBits(7);
                        if (idx + rep > hlit + hdist) throw TE('Invalid repeat length');
                        while (rep--) lens[idx++] = val;
                    }
                }
                if (!lens[256]) throw TE('Missing end-of-block code');
                lit = new Huff(lens.subarray(0, hlit));
                dist = new Huff(lens.subarray(hlit));
            }
            for (;;) {
                var sy = decode(lit);
                if (sy < 256) emit(sy);
                else if (sy === 256) break;
                else {
                    sy -= 257;
                    if (sy >= 29) throw TE('Invalid length code');
                    var L = LEN_BASE[sy] + getBits(LEN_EXTRA[sy]);
                    var ds = decode(dist);
                    if (ds >= 30) throw TE('Invalid distance code');
                    var D = DIST_BASE[ds] + getBits(DIST_EXTRA[ds]);
                    if (D > all.length) throw TE('Invalid distance: too far back');
                    var from = all.length - D;
                    for (var c = 0; c < L; c++) all.push(all[from + c]);
                }
            }
        } else throw TE('Invalid block type');
    }
    if (bit) { bit = 0; pos++; }
    return { out: new Uint8Array(all), end: pos };
}

/* ---- the formats' framing ---- */
/* (brotli, RFC 7932: decoded natively, platform_api.c; encoded as uncompressed meta-blocks of at most 64 KiB, a
 * stream every decoder reads) */
function brotliDecode(data) {
    var r = global.__cyberBrotliDecode(data.slice().buffer);
    if (r[0] === 1) throw NEED;
    if (r[0] !== 0) throw TE('Invalid brotli data');
    return { out: new Uint8Array(r[1]), end: r[2] };
}
function brotliEncode(data) {
    var out = [], acc = 0, nb = 0;
    var bits = function (v, n) { for (var i = 0; i < n; i++) { acc |= ((v >>> i) & 1) << nb; nb++; if (nb === 8) { out.push(acc); acc = 0; nb = 0; } } };
    var align = function () { if (nb) { out.push(acc); acc = 0; nb = 0; } };
    bits(0, 1);                         /* (WBITS: 16) */
    for (var p = 0; p < data.length; p += 65536) {
        var len = Math.min(65536, data.length - p);
        bits(0, 1);                     /* ISLAST */
        bits(0, 2);                     /* MNIBBLES: 4 */
        bits(len - 1, 16);              /* MLEN - 1 */
        bits(1, 1);                     /* ISUNCOMPRESSED */
        align();
        for (var k = 0; k < len; k++) out.push(data[p + k]);
    }
    bits(1, 1); bits(1, 1);             /* ISLAST, ISLASTEMPTY */
    align();
    return new Uint8Array(out);
}
function decodeAll(format, data) {
    /* returns { out, end } or throws NEED / TypeError */
    if (format === 'brotli') return brotliDecode(data);
    if (format === 'deflate-raw') return inflateRaw(data, 0);
    if (format === 'deflate') {
        if (data.length < 2) throw NEED;
        var cmf = data[0], flg = data[1];
        if ((cmf & 0x0f) !== 8 || (cmf >> 4) > 7) throw TE('Invalid zlib header');
        if (((cmf << 8) | flg) % 31) throw TE('Invalid zlib header check');
        if (flg & 0x20) throw TE('A preset dictionary is not supported');
        var r = inflateRaw(data, 2);
        if (r.end + 4 > data.length) throw NEED;
        var want = ((data[r.end] << 24) | (data[r.end + 1] << 16) | (data[r.end + 2] << 8) | data[r.end + 3]) >>> 0;
        if (adler32(1, r.out) !== want) throw TE('Incorrect adler32 checksum');
        return { out: r.out, end: r.end + 4 };
    }
    /* gzip */
    if (data.length < 10) throw NEED;
    if (data[0] !== 0x1f || data[1] !== 0x8b) throw TE('Invalid gzip header');
    if (data[2] !== 8) throw TE('Unknown gzip compression method');
    var f = data[3], p = 10;
    if (f & 0xe0) throw TE('Unknown gzip header flags');
    if (f & 4) { if (p + 2 > data.length) throw NEED; var xl = data[p] | (data[p + 1] << 8); p += 2 + xl; if (p > data.length) throw NEED; }
    if (f & 8) { while (p < data.length && data[p]) p++; if (p >= data.length) throw NEED; p++; }
    if (f & 16) { while (p < data.length && data[p]) p++; if (p >= data.length) throw NEED; p++; }
    if (f & 2) {
        if (p + 2 > data.length) throw NEED;
        var hc = crc32(0, data.subarray(0, p)) & 0xffff;
        if ((data[p] | (data[p + 1] << 8)) !== hc) throw TE('Incorrect gzip header checksum');
        p += 2;
    }
    var g = inflateRaw(data, p);
    if (g.end + 8 > data.length) throw NEED;
    var e = g.end;
    var crc = (data[e] | (data[e + 1] << 8) | (data[e + 2] << 16) | (data[e + 3] << 24)) >>> 0;
    var isize = (data[e + 4] | (data[e + 5] << 8) | (data[e + 6] << 16) | (data[e + 7] << 24)) >>> 0;
    if (crc32(0, g.out) !== crc) throw TE('Incorrect gzip checksum');
    if ((g.out.length >>> 0) !== isize) throw TE('Incorrect gzip length');
    return { out: g.out, end: e + 8 };
}
function encodeAll(format, data) {
    if (format === 'brotli') return brotliEncode(data);
    if (nativeDeflate) {
        var r = nativeDeflate(format === 'deflate-raw' ? 0 : format === 'deflate' ? 1 : 2, data.buffer.slice(data.byteOffset, data.byteOffset + data.length));
        if (r) return new Uint8Array(r);
    }
    var raw = deflateRaw(data);
    if (format === 'deflate-raw') return raw;
    if (format === 'deflate') {
        var out = new Uint8Array(raw.length + 6), a = adler32(1, data);
        out[0] = 0x78; out[1] = 0x9c;
        out.set(raw, 2);
        out[raw.length + 2] = a >>> 24; out[raw.length + 3] = (a >>> 16) & 0xff; out[raw.length + 4] = (a >>> 8) & 0xff; out[raw.length + 5] = a & 0xff;
        return out;
    }
    var gz = new Uint8Array(raw.length + 18), c = crc32(0, data), n = data.length >>> 0;
    gz.set([0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 255]);
    gz.set(raw, 10);
    var e = raw.length + 10;
    gz[e] = c & 0xff; gz[e + 1] = (c >>> 8) & 0xff; gz[e + 2] = (c >>> 16) & 0xff; gz[e + 3] = c >>> 24;
    gz[e + 4] = n & 0xff; gz[e + 5] = (n >>> 8) & 0xff; gz[e + 6] = (n >>> 16) & 0xff; gz[e + 7] = n >>> 24;
    return gz;
}

/* ---- the streams ---- */
var FORMATS = ['deflate', 'deflate-raw', 'gzip'];
if (typeof global.__cyberBrotliDecode === 'function') FORMATS.push('brotli');
function format(v, what) {
    if (arguments.length < 1 || v === undefined) throw TE("Failed to construct '" + what + "': 1 argument required, but only 0 present.");
    var f = String(v);
    if (FORMATS.indexOf(f) < 0) throw TE("Failed to construct '" + what + "': Unsupported compression format: '" + f + "'");
    return f;
}
function chunkBytes(chunk) {
    var isShared = function (b) { return typeof SharedArrayBuffer !== 'undefined' && b instanceof SharedArrayBuffer || Object.prototype.toString.call(b) === '[object SharedArrayBuffer]'; };
    if (chunk instanceof ArrayBuffer || Object.prototype.toString.call(chunk) === '[object ArrayBuffer]') return new Uint8Array(chunk.slice(0));
    if (ArrayBuffer.isView(chunk)) {
        if (isShared(chunk.buffer)) throw TE('The chunk is a view on a SharedArrayBuffer');
        return new Uint8Array(chunk.buffer, chunk.byteOffset, chunk.byteLength).slice();
    }
    throw TE('The chunk is not a BufferSource');
}
function concat(a, b) { var o = new Uint8Array(a.length + b.length); o.set(a); o.set(b, a.length); return o; }
var STATE = new WeakMap();
function CompressionStream(fmt) {
    if (!new.target) throw TE("Failed to construct 'CompressionStream': Please use the 'new' operator");
    var f = format.apply(null, arguments.length ? [fmt, 'CompressionStream'] : [undefined, 'CompressionStream']);
    var input = new Uint8Array(0);
    var ts = new global.TransformStream({
        transform: function (chunk) { input = concat(input, chunkBytes(chunk)); },
        flush: function (c) { var out = encodeAll(f, input); input = null; if (out.length) c.enqueue(out); }
    });
    STATE.set(this, ts);
}
function DecompressionStream(fmt) {
    if (!new.target) throw TE("Failed to construct 'DecompressionStream': Please use the 'new' operator");
    var f = format.apply(null, arguments.length ? [fmt, 'DecompressionStream'] : [undefined, 'DecompressionStream']);
    var input = new Uint8Array(0), ended = false;
    var ts = new global.TransformStream({
        transform: function (chunk, c) {
            var b = chunkBytes(chunk);
            if (ended) { if (b.length) throw TE('Junk found after the end of the compressed data'); return; }
            input = concat(input, b);
            var r;
            try { r = decodeAll(f, input); } catch (e) { if (e === NEED) return; throw e instanceof TypeError ? e : TE(String(e)); }
            ended = true;
            if (r.out.length) c.enqueue(r.out);
            if (r.end < input.length) {
                /* (its output given first; the extra bytes then an error) */
                global.setTimeout(function () { try { c.error(TE('Junk found after the end of the compressed data')); } catch (e) { } }, 0);
            }
            input = null;
        },
        flush: function () { if (!ended) throw TE('The compressed data ended early'); }
    });
    STATE.set(this, ts);
}
[CompressionStream, DecompressionStream].forEach(function (C) {
    var name = C.name;
    ['readable', 'writable'].forEach(function (k) {
        var g = { get: function () { var t = STATE.get(this); if (!t || !(this instanceof C)) throw TE('Illegal invocation'); return t[k]; } }.get;
        Object.defineProperty(g, 'name', { value: 'get ' + k });
        Object.defineProperty(C.prototype, k, { get: g, enumerable: true, configurable: true });
    });
    Object.defineProperty(C, 'length', { value: 1 });
    Object.defineProperty(C, 'prototype', { writable: false });
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
    Object.defineProperty(global, name, { value: C, writable: true, enumerable: false, configurable: true });
});
})
