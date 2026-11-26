/*
 * webcrypto.js - the Web Cryptography API: Crypto, SubtleCrypto, CryptoKey.
 * Installed in each realm by platform_api_install (browser/platform_api.c),
 * called as fn(global, window).  The primitives are natives of
 * browser/webcrypto.c (globalThis.__cyberWC, taken here and removed):
 * hashes, HMAC, AES, RSA, EC, X25519/X448, HKDF, PBKDF2.  Done here: the
 * algorithm normalization, keys and their formats (raw, jwk, spki, pkcs8:
 * DER written and read here), usages and errors, AES-CTR's counter length
 * and AES-KW over AES-ECB, Ed25519 and Ed448 (BigInt), SHAKE256.
 */
(function (global, win) {
'use strict';
var N = global.__cyberWC;
if (!N) return;
try { delete global.__cyberWC; } catch (e) { }

/* ---- errors and bytes ---- */
function DE(name, msg) { return new (global.DOMException || Error)(msg || name, name); }
function u8(b) { return b instanceof Uint8Array ? b : new Uint8Array(b); }
function ab(u) { var c = new Uint8Array(u.length); c.set(u); return c.buffer; }
function concat() {
    var n = 0, i;
    for (i = 0; i < arguments.length; i++) n += arguments[i].length;
    var r = new Uint8Array(n), o = 0;
    for (i = 0; i < arguments.length; i++) { r.set(arguments[i], o); o += arguments[i].length; }
    return r;
}
function eq(a, b) { if (a.length !== b.length) return false; for (var i = 0; i < a.length; i++) if (a[i] !== b[i]) return false; return true; }
/* (a BufferSource: its bytes, copied) */
function isBuffer(v) { return v instanceof ArrayBuffer || (typeof SharedArrayBuffer === 'function' && v instanceof SharedArrayBuffer) || ArrayBuffer.isView(v); }
/* (a detached buffer: no bytes, as WebIDL's copy of it) */
function bytesOf(v, what) {
    /* (BufferSource is not [AllowShared]: a shared buffer, or a view of one, a TypeError) */
    var sh_ = Object.prototype.toString.call(v) === '[object SharedArrayBuffer]' || (ArrayBuffer.isView(v) && Object.prototype.toString.call(v.buffer) === '[object SharedArrayBuffer]');
    if (sh_) throw new TypeError((what || 'Argument') + ' must not be a shared buffer');
    if (v instanceof ArrayBuffer || (typeof SharedArrayBuffer === 'function' && v instanceof SharedArrayBuffer)) { try { return new Uint8Array(v).slice(); } catch (e) { return new Uint8Array(0); } }
    if (ArrayBuffer.isView(v)) { try { return new Uint8Array(v.buffer, v.byteOffset, v.byteLength).slice(); } catch (e) { return new Uint8Array(0); } }
    throw new TypeError((what || 'Argument') + ' is not a BufferSource');
}
var B64 = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_';
function b64u(u) {
    var s = '', i;
    for (i = 0; i + 2 < u.length; i += 3) { var n = (u[i] << 16) | (u[i + 1] << 8) | u[i + 2]; s += B64[n >> 18] + B64[(n >> 12) & 63] + B64[(n >> 6) & 63] + B64[n & 63]; }
    if (u.length - i === 1) { var m = u[i] << 16; s += B64[m >> 18] + B64[(m >> 12) & 63]; }
    else if (u.length - i === 2) { var k = (u[i] << 16) | (u[i + 1] << 8); s += B64[k >> 18] + B64[(k >> 12) & 63] + B64[(k >> 6) & 63]; }
    return s;
}
function unb64u(s) {
    if (typeof s !== 'string' || !/^[A-Za-z0-9_-]*$/.test(s) || s.length % 4 === 1) throw DE('DataError', 'invalid base64url');
    var out = [], buf = 0, bits = 0;
    for (var i = 0; i < s.length; i++) {
        buf = (buf << 6) | B64.indexOf(s[i]); bits += 6;
        if (bits >= 8) { bits -= 8; out.push((buf >> bits) & 0xff); }
    }
    return new Uint8Array(out);
}
function bigOf(u) { var r = 0n; for (var i = 0; i < u.length; i++) r = (r << 8n) | BigInt(u[i]); return r; }
function bytesBE(x, n) { var r = new Uint8Array(n); for (var i = n - 1; i >= 0; i--) { r[i] = Number(x & 0xffn); x >>= 8n; } return r; }
function bigLE(u) { var r = 0n; for (var i = u.length - 1; i >= 0; i--) r = (r << 8n) | BigInt(u[i]); return r; }
function bytesLE(x, n) { var r = new Uint8Array(n); for (var i = 0; i < n; i++) { r[i] = Number(x & 0xffn); x >>= 8n; } return r; }
function utf8(s) { return new TextEncoder().encode(s); }

/* ---- DER ---- */
function derLen(n) {
    if (n < 0x80) return [n];
    var b = [];
    while (n > 0) { b.unshift(n & 0xff); n = Math.floor(n / 256); }
    return [0x80 | b.length].concat(b);
}
function der(tag, content) { return concat(new Uint8Array([tag].concat(derLen(content.length))), content); }
function derSeq() { return der(0x30, concat.apply(null, arguments)); }
function derInt(u) {
    var i = 0;
    while (i < u.length - 1 && u[i] === 0) i++;
    u = u.subarray(i);
    if (u.length === 0) u = new Uint8Array([0]);
    if (u[0] & 0x80) u = concat(new Uint8Array([0]), u);
    return der(0x02, u);
}
function derOid(s) {
    var p = s.split('.').map(Number), out = [p[0] * 40 + p[1]];
    for (var i = 2; i < p.length; i++) {
        var v = p[i], b = [v & 0x7f];
        v = Math.floor(v / 128);
        while (v > 0) { b.unshift(0x80 | (v & 0x7f)); v = Math.floor(v / 128); }
        out = out.concat(b);
    }
    return der(0x06, new Uint8Array(out));
}
var DER_NULL = new Uint8Array([5, 0]);
/* (a DER element at p: {tag, start, end (of content), next}) */
function derRead(u, p, lim) {
    if (lim === undefined) lim = u.length;
    if (p + 2 > lim) throw DE('DataError', 'truncated DER');
    var tag = u[p], l = u[p + 1], q = p + 2;
    if (l & 0x80) {
        var n = l & 0x7f;
        if (n === 0 || n > 4 || q + n > lim) throw DE('DataError', 'bad DER length');
        l = 0;
        for (var i = 0; i < n; i++) l = l * 256 + u[q + i];
        q += n;
        if (l < 0x80 || (n > 1 && u[p + 2] === 0)) throw DE('DataError', 'non-minimal DER length');
    }
    if (q + l > lim) throw DE('DataError', 'truncated DER');
    return { tag: tag, start: q, end: q + l, next: q + l, bytes: u.subarray(q, q + l) };
}
function derChildren(u, el) {
    var out = [], p = el.start;
    while (p < el.end) { var c = derRead(u, p, el.end); out.push(c); p = c.next; }
    return out;
}
function oidStr(b) {
    var out = [Math.floor(b[0] / 40), b[0] % 40], v = 0;
    for (var i = 1; i < b.length; i++) { v = v * 128 + (b[i] & 0x7f); if (!(b[i] & 0x80)) { out.push(v); v = 0; } }
    return out.join('.');
}
function derIntBytes(el) {
    if (el.tag !== 2) throw DE('DataError', 'INTEGER expected');
    var b = el.bytes, i = 0;
    while (i < b.length - 1 && b[i] === 0) i++;
    return b.subarray(i);
}
var OID = { rsa: '1.2.840.113549.1.1.1', ec: '1.2.840.10045.2.1', 'P-256': '1.2.840.10045.3.1.7', 'P-384': '1.3.132.0.34', 'P-521': '1.3.132.0.35',
            Ed25519: '1.3.101.112', X25519: '1.3.101.110', Ed448: '1.3.101.113', X448: '1.3.101.111' };
function curveOfOid(o) { for (var k in OID) if (OID[k] === o && /^P-/.test(k)) return k; return null; }
/* (SubjectPublicKeyInfo and PrivateKeyInfo) */
function spkiWrap(algId, pub) { return derSeq(algId, der(0x03, concat(new Uint8Array([0]), pub))); }
function spkiRead(u) {
    var top = derRead(u, 0);
    if (top.tag !== 0x30 || top.next !== u.length) throw DE('DataError', 'bad SubjectPublicKeyInfo');
    var ch = derChildren(u, top);
    if (ch.length !== 2 || ch[0].tag !== 0x30 || ch[1].tag !== 0x03) throw DE('DataError', 'bad SubjectPublicKeyInfo');
    var alg = derChildren(u, ch[0]);
    if (!alg.length || alg[0].tag !== 6) throw DE('DataError', 'bad AlgorithmIdentifier');
    var bs = ch[1].bytes;
    if (!bs.length || bs[0] !== 0) throw DE('DataError', 'bad BIT STRING');
    return { oid: oidStr(alg[0].bytes), params: alg[1] || null, key: bs.subarray(1) };
}
function pkcs8Wrap(algId, priv) { return derSeq(derInt(new Uint8Array([0])), algId, der(0x04, priv)); }
function pkcs8Read(u) {
    var top = derRead(u, 0);
    if (top.tag !== 0x30 || top.next !== u.length) throw DE('DataError', 'bad PrivateKeyInfo');
    var ch = derChildren(u, top);
    if (ch.length < 3 || ch[0].tag !== 2 || ch[1].tag !== 0x30 || ch[2].tag !== 4) throw DE('DataError', 'bad PrivateKeyInfo');
    var alg = derChildren(u, ch[1]);
    if (!alg.length || alg[0].tag !== 6) throw DE('DataError', 'bad AlgorithmIdentifier');
    return { oid: oidStr(alg[0].bytes), params: alg[1] || null, key: ch[2].bytes };
}

/* ---- Keccak (32-bit halves of each lane): SHAKE, cSHAKE, KMAC, TurboSHAKE, KangarooTwelve ---- */
var KRC32 = [1, 0, 0x8082, 0, 0x808a, 0x80000000, 0x80008000, 0x80000000, 0x808b, 0, 0x80000001, 0, 0x80008081, 0x80000000, 0x8009, 0x80000000,
    0x8a, 0, 0x88, 0, 0x80008009, 0, 0x8000000a, 0, 0x8000808b, 0, 0x8b, 0x80000000, 0x8089, 0x80000000, 0x8003, 0x80000000,
    0x8002, 0x80000000, 0x80, 0x80000000, 0x800a, 0, 0x8000000a, 0x80000000, 0x80008081, 0x80000000, 0x8080, 0x80000000, 0x80000001, 0, 0x80008008, 0x80000000];
var KROT = [0, 1, 62, 28, 27, 36, 44, 6, 55, 20, 3, 10, 43, 25, 39, 41, 45, 15, 21, 8, 18, 2, 61, 56, 14];
/* (Keccak-p[1600, nr]: the last nr rounds) */
function keccakP(st, nr) {
    var C = new Int32Array(10), B = new Int32Array(50), x, y, i;
    for (var round = 24 - nr; round < 24; round++) {
        for (x = 0; x < 5; x++) {
            C[2 * x] = st[2 * x] ^ st[2 * x + 10] ^ st[2 * x + 20] ^ st[2 * x + 30] ^ st[2 * x + 40];
            C[2 * x + 1] = st[2 * x + 1] ^ st[2 * x + 11] ^ st[2 * x + 21] ^ st[2 * x + 31] ^ st[2 * x + 41];
        }
        for (x = 0; x < 5; x++) {
            var a = (x + 1) % 5, bq = (x + 4) % 5;
            var lo = C[2 * a], hi = C[2 * a + 1];
            var dlo = C[2 * bq] ^ ((lo << 1) | (hi >>> 31)), dhi = C[2 * bq + 1] ^ ((hi << 1) | (lo >>> 31));
            for (y = 0; y < 5; y++) { st[2 * (x + 5 * y)] ^= dlo; st[2 * (x + 5 * y) + 1] ^= dhi; }
        }
        for (x = 0; x < 5; x++) for (y = 0; y < 5; y++) {
            i = x + 5 * y;
            var l = st[2 * i], h = st[2 * i + 1], n = KROT[i], nl, nh;
            if (n === 0) { nl = l; nh = h; }
            else if (n < 32) { nl = (l << n) | (h >>> (32 - n)); nh = (h << n) | (l >>> (32 - n)); }
            else if (n === 32) { nl = h; nh = l; }
            else { var m = n - 32; nl = (h << m) | (l >>> (32 - m)); nh = (l << m) | (h >>> (32 - m)); }
            var j = y + 5 * ((2 * x + 3 * y) % 5);
            B[2 * j] = nl; B[2 * j + 1] = nh;
        }
        for (y = 0; y < 5; y++) for (x = 0; x < 5; x++) {
            i = x + 5 * y;
            var i1 = (x + 1) % 5 + 5 * y, i2 = (x + 2) % 5 + 5 * y;
            st[2 * i] = B[2 * i] ^ (~B[2 * i1] & B[2 * i2]);
            st[2 * i + 1] = B[2 * i + 1] ^ (~B[2 * i1 + 1] & B[2 * i2 + 1]);
        }
        st[0] ^= KRC32[2 * round]; st[1] ^= KRC32[2 * round + 1];
    }
}
/* (a sponge of rate bytes over msg, the padding's first byte pad, out bytes, nr rounds) */
function sponge(rate, msg, pad, out, nr) {
    var st = new Int32Array(50), su8 = new Uint8Array(st.buffer), off = 0, n = msg.length, k;
    while (n - off >= rate) {
        for (k = 0; k < rate; k++) su8[k] ^= msg[off + k];
        keccakP(st, nr);
        off += rate;
    }
    for (k = 0; off + k < n; k++) su8[k] ^= msg[off + k];
    su8[n - off] ^= pad;
    su8[rate - 1] ^= 0x80;
    keccakP(st, nr);
    var r = new Uint8Array(out), o = 0;
    while (true) {
        var t = Math.min(rate, out - o);
        r.set(su8.subarray(0, t), o);
        o += t;
        if (o >= out) break;
        keccakP(st, nr);
    }
    return r;
}
function shake256(msg, n) { return sponge(136, msg, 0x1f, n, 24); }
/* (SP 800-185 encodings) */
function bigBytes(x) { var b = []; do { b.unshift(x % 256); x = Math.floor(x / 256); } while (x > 0); return b; }
function leftEncode(x) { var b = bigBytes(x); return new Uint8Array([b.length].concat(b)); }
function rightEncode(x) { var b = bigBytes(x); return new Uint8Array(b.concat([b.length])); }
function encodeString(sb) { return concat(leftEncode(sb.length * 8), sb); }
function bytepad(x, w) {
    var z = concat(leftEncode(w), x), p = new Uint8Array(Math.ceil(z.length / w) * w);
    p.set(z);
    return p;
}
function cshake(rate, X, L, Nn, S) {
    if (!Nn.length && !S.length) return sponge(rate, X, 0x1f, L, 24);
    return sponge(rate, concat(bytepad(concat(encodeString(Nn), encodeString(S)), rate), X), 0x04, L, 24);
}
function kmac(rate, K, X, Lbits, S) {
    var nx = concat(bytepad(encodeString(K), rate), X, rightEncode(Lbits));
    return cshake(rate, nx, Lbits / 8, utf8('KMAC'), S);
}
function turboshake(rate, M, D, L) { return sponge(rate, M, D, L, 12); }
function lengthEncode(x) { var b = x === 0 ? [] : bigBytes(x); return new Uint8Array(b.concat([b.length])); }
function kt(rate, cvLen, M, C, L) {
    var S = concat(M, C, lengthEncode(C.length)), B = 8192;
    if (S.length <= B) return turboshake(rate, S, 0x07, L);
    var parts = [S.subarray(0, B), new Uint8Array([3, 0, 0, 0, 0, 0, 0, 0])], n = 0;
    for (var off = B; off < S.length; off += B) { parts.push(turboshake(rate, S.subarray(off, Math.min(off + B, S.length)), 0x0b, cvLen)); n++; }
    parts.push(lengthEncode(n), new Uint8Array([0xff, 0xff]));
    return turboshake(rate, concat.apply(null, parts), 0x06, L);
}
function sha512(m) { return new Uint8Array(N.digest('SHA-512', ab(m))); }

/* ---- Edwards curves: Ed25519 and Ed448 (RFC 8032) ---- */
function modp(a, p) { a %= p; return a < 0n ? a + p : a; }
function powmod(b, e, p) { var r = 1n; b = modp(b, p); while (e > 0n) { if (e & 1n) r = r * b % p; b = b * b % p; e >>= 1n; } return r; }
function inv(a, p) { return powmod(a, p - 2n, p); }
function EdCurve(o) { for (var k in o) this[k] = o[k]; }
EdCurve.prototype = {
    add: function (P, Q) {   /* (extended coordinates for a = -1 / projective for a = 1; done affine-free with the unified formula) */
        var p = this.p, a = this.a, d = this.d;
        var x1 = P[0], y1 = P[1], z1 = P[2], x2 = Q[0], y2 = Q[1], z2 = Q[2];
        var A = z1 * z2 % p, B = A * A % p, C = x1 * x2 % p, D = y1 * y2 % p, E = d * C % p * D % p;
        var F = modp(B - E, p), G = (B + E) % p;
        var x3 = A * F % p * modp((x1 + y1) * (x2 + y2) - C - D, p) % p;
        var y3 = A * G % p * modp(D - a * C, p) % p;
        var z3 = F * G % p;
        return [x3, y3, z3];
    },
    mul: function (k, P) {
        var R = [0n, 1n, 1n], Q = P;
        while (k > 0n) { if (k & 1n) R = this.add(R, Q); Q = this.add(Q, Q); k >>= 1n; }
        return R;
    },
    affine: function (P) { var zi = inv(P[2], this.p); return [P[0] * zi % this.p, P[1] * zi % this.p]; },
    encode: function (P) {
        var A = this.affine(P), b = bytesLE(A[1], this.blen);
        if (A[0] & 1n) b[this.blen - 1] |= 0x80;
        return b;
    },
    decode: function (b) {
        if (b.length !== this.blen) return null;
        var c = b.slice(), sign = (c[this.blen - 1] >> 7) & 1;
        c[this.blen - 1] &= 0x7f;
        var y = bigLE(c), p = this.p;
        if (y >= p) return null;
        var u = modp(y * y - 1n, p), v = modp(this.d * y * y - this.a, p);
        var x = this.sqrtRatio(u, v);
        if (x === null) return null;
        if (x === 0n && sign) return null;
        if (Number(x & 1n) !== sign) x = p - x;
        return [x, y, 1n];
    },
    eqPt: function (P, Q) {
        var p = this.p;
        return modp(P[0] * Q[2] - Q[0] * P[2], p) === 0n && modp(P[1] * Q[2] - Q[1] * P[2], p) === 0n;
    }
};
var ED25519 = new EdCurve({
    p: (1n << 255n) - 19n, a: -1n, blen: 32, L: (1n << 252n) + 27742317777372353535851937790883648493n,
    hash: function (m) { return sha512(m); },
    sqrtRatio: function (u, v) {
        var p = this.p, x = u * powmod(v, 3n, p) % p * powmod(u * powmod(v, 7n, p) % p, (p - 5n) / 8n, p) % p;
        var vx2 = v * x % p * x % p;
        if (vx2 === u % p) return x;
        if (vx2 === modp(-u, p)) return x * powmod(2n, (p - 1n) / 4n, p) % p;
        return null;
    }
});
ED25519.d = modp(-121665n * inv(121666n, ED25519.p), ED25519.p);
(function () {
    var y = 4n * inv(5n, ED25519.p) % ED25519.p;
    var P = ED25519.decode(bytesLE(y, 32));
    ED25519.B = P;
})();
var ED448 = new EdCurve({
    p: (1n << 448n) - (1n << 224n) - 1n, a: 1n, d: 0n, blen: 57,
    L: (1n << 446n) - 13818066809895115352007386748515426880336692474882178609894547503885n,
    sqrtRatio: function (u, v) {
        var p = this.p, x = u * u % p * u % p * v % p * powmod(u * u % p * u % p * u % p * u % p * powmod(v, 3n, p) % p, (p - 3n) / 4n, p) % p;
        if (v * x % p * x % p === u % p) return x;
        return null;
    }
});
ED448.d = modp(-39081n, ED448.p);
ED448.B = [224580040295924300187604334099896036246789641632564134246125461686950415467406032909029192869357953282578032075146446173674602635247710n,
           298819210078481492676017930443930673437544040154080242095928241372331506189835876003536878655418784733982303233503462500531545062832660n, 1n];
function ed448dom(ctx) { return concat(utf8('SigEd448'), new Uint8Array([0, ctx.length]), ctx); }
function edSecret(C, seed) {
    var h = C === ED25519 ? sha512(seed) : shake256(seed, 114), n = C.blen;
    var a = h.slice(0, n);
    if (C === ED25519) { a[0] &= 248; a[31] &= 127; a[31] |= 64; }
    else { a[0] &= 252; a[56] = 0; a[55] |= 128; }
    return { s: bigLE(a), prefix: h.subarray(n) };
}
function edH(C, ctx, parts) {
    var m = concat.apply(null, parts);
    if (C === ED25519) return bigLE(sha512(m));
    return bigLE(shake256(concat(ed448dom(ctx), m), 114));
}
function edPublic(C, seed) { return C.encode(C.mul(edSecret(C, seed).s, C.B)); }
function edSign(C, seed, msg, ctx) {
    var sk = edSecret(C, seed), A = C.encode(C.mul(sk.s, C.B));
    var r = edH(C, ctx, [sk.prefix, msg]) % C.L;
    var R = C.encode(C.mul(r, C.B));
    var k = edH(C, ctx, [R, A, msg]) % C.L;
    var S = (r + k * sk.s) % C.L;
    return concat(R, bytesLE(S, C.blen));
}
function edVerify(C, pub, msg, sig, ctx) {
    var n = C.blen;
    if (sig.length !== 2 * n) return false;
    var A = C.decode(pub), R = C.decode(sig.subarray(0, n));
    if (!A || !R) return false;
    var S = bigLE(sig.subarray(n));
    if (S >= C.L) return false;
    var k = edH(C, ctx, [sig.subarray(0, n), pub, msg]) % C.L;
    /* (a public key of small order: rejected, as BoringSSL and the WebCrypto tests have it; then [S]B = R + [k]A exactly) */
    var h = C === ED25519 ? 8n : 4n, ID = [0n, 1n, 1n];
    if (C.eqPt(C.mul(h, A), ID)) return false;
    var lhs = C.mul(S, C.B), rhs = C.add(R, C.mul(k, A));
    return C.eqPt(lhs, rhs);
}

/* ---- CryptoKey ---- */
var KEY = Symbol('cryptokey');
function CryptoKey() { throw new TypeError('Illegal constructor'); }
function makeKey(type, extractable, algorithm, usages, handle) {
    var k = Object.create(CryptoKey.prototype);
    var order = ['encrypt', 'decrypt', 'sign', 'verify', 'deriveKey', 'deriveBits', 'wrapKey', 'unwrapKey', 'encapsulateKey', 'encapsulateBits', 'decapsulateKey', 'decapsulateBits'];
    var us = order.filter(function (u) { return usages.indexOf(u) >= 0; });
    Object.defineProperty(k, KEY, { value: { type: type, extractable: !!extractable, algorithm: algorithm, usages: us, handle: handle, algCache: null, usagesCache: null } });
    return k;
}
function keyOf(k) {
    if (!k || typeof k !== 'object' || !Object.prototype.hasOwnProperty.call(k, KEY)) throw new TypeError('Illegal invocation: not a CryptoKey');
    return k[KEY];
}
function isKey(k) { return !!k && typeof k === 'object' && Object.prototype.hasOwnProperty.call(k, KEY); }
/* (structured clone, platform_api.js: a key's state kept for the realms of this heap by id, made again in the receiver's) */
(function () {
    var sh = global.__cyberShared && typeof global.__cyberShared === 'object' ? global.__cyberShared : null;
    var reg = function () { var r = sh ? (sh.cryptoKeys || (sh.cryptoKeys = { seq: 0, map: {} })) : null; return r; };
    Object.defineProperty(global, '__cyberCryptoKeyWire', { configurable: true, value: function (k) {
        var r = reg();
        if (!r || !isKey(k)) return null;
        var id = ++r.seq;
        r.map[id] = k[KEY];
        return id;
    } });
    Object.defineProperty(global, '__cyberCryptoKeyMake', { configurable: true, value: function (id) {
        var r = reg(), s = r && r.map[id];
        if (!s) throw new global.DOMException('The CryptoKey could not be deserialized.', 'DataCloneError');
        return makeKey(s.type, s.extractable, cloneAlg(s.algorithm), s.usages, s.handle);
    } });
})();
function cloneAlg(a) {
    var o = {};
    for (var k in a) {
        var v = a[k];
        if (v instanceof Uint8Array || (ArrayBuffer.isView(v) && Object.prototype.toString.call(v) === '[object Uint8Array]')) o[k] = new Uint8Array(v);
        else if (v && typeof v === 'object') o[k] = cloneAlg(v);
        else o[k] = v;
    }
    return o;
}
Object.defineProperty(CryptoKey.prototype, 'type', { get: function () { return keyOf(this).type; }, enumerable: true, configurable: true });
Object.defineProperty(CryptoKey.prototype, 'extractable', { get: function () { return keyOf(this).extractable; }, enumerable: true, configurable: true });
Object.defineProperty(CryptoKey.prototype, 'algorithm', { get: function () { var K = keyOf(this); return K.algCache || (K.algCache = cloneAlg(K.algorithm)); }, enumerable: true, configurable: true });
Object.defineProperty(CryptoKey.prototype, 'usages', { get: function () { var K = keyOf(this); return K.usagesCache || (K.usagesCache = K.usages.slice()); }, enumerable: true, configurable: true });
Object.defineProperty(CryptoKey.prototype, Symbol.toStringTag, { value: 'CryptoKey', configurable: true });

/* ---- algorithm normalization (WebIDL dictionaries) ---- */
function enforceRange(v, max, what) {
    var x = Number(v);
    if (x !== x || x === Infinity || x === -Infinity) throw new TypeError(what + ' is not a finite number');
    x = Math.trunc(x);
    if (x < 0 || x > max) throw new TypeError(what + ' is outside the accepted range');
    return x;
}
var DICTS = {
    Algorithm: [],
    AesCbcParams: [['iv', 'buffer', 1]],
    AesCtrParams: [['counter', 'buffer', 1], ['length', 'octet', 1]],
    AesGcmParams: [['additionalData', 'buffer', 0], ['iv', 'buffer', 1], ['tagLength', 'octet', 0]],
    AeadParams: [['additionalData', 'buffer', 0], ['iv', 'buffer', 1], ['tagLength', 'octet', 0]],
    AesKeyGenParams: [['length', 'ushort', 1]],
    AesDerivedKeyParams: [['length', 'ushort', 1]],
    HmacImportParams: [['hash', 'hash', 1], ['length', 'ulong', 0]],
    HmacKeyGenParams: [['hash', 'hash', 1], ['length', 'ulong', 0]],
    RsaHashedKeyGenParams: [['hash', 'hash', 1], ['modulusLength', 'ulong', 1], ['publicExponent', 'bigint', 1]],
    RsaHashedImportParams: [['hash', 'hash', 1]],
    RsaPssParams: [['saltLength', 'ulong', 1]],
    RsaOaepParams: [['label', 'buffer', 0]],
    EcKeyGenParams: [['namedCurve', 'string', 1]],
    EcKeyImportParams: [['namedCurve', 'string', 1]],
    EcdsaParams: [['hash', 'hash', 1]],
    EcdhKeyDeriveParams: [['public', 'key', 1]],
    HkdfParams: [['hash', 'hash', 1], ['info', 'buffer', 1], ['salt', 'buffer', 1]],
    Pbkdf2Params: [['hash', 'hash', 1], ['iterations', 'ulong', 1], ['salt', 'buffer', 1]],
    Ed448Params: [['context', 'buffer', 0]],
    CShakeParams: [['customization', 'buffer', 0], ['functionName', 'buffer', 0], ['outputLength', 'ulong', 1]],
    TurboShakeParams: [['domainSeparation', 'octet', 0], ['outputLength', 'ulong', 1]],
    KangarooTwelveParams: [['customization', 'buffer', 0], ['outputLength', 'ulong', 1]],
    KmacKeyGenParams: [['length', 'ulong', 0]],
    KmacImportParams: [['length', 'ulong', 0]],
    KmacParams: [['customization', 'buffer', 0], ['outputLength', 'ulong', 1]]
};
var RSA = { 'RSASSA-PKCS1-v1_5': 1, 'RSA-PSS': 1, 'RSA-OAEP': 1 }, AES = { 'AES-CTR': 1, 'AES-CBC': 1, 'AES-GCM': 1, 'AES-KW': 1 };
var REG = {
    digest: { 'SHA-1': 'Algorithm', 'SHA-256': 'Algorithm', 'SHA-384': 'Algorithm', 'SHA-512': 'Algorithm', 'SHA3-256': 'Algorithm', 'SHA3-384': 'Algorithm', 'SHA3-512': 'Algorithm',
        'cSHAKE128': 'CShakeParams', 'cSHAKE256': 'CShakeParams', 'TurboSHAKE128': 'TurboShakeParams', 'TurboSHAKE256': 'TurboShakeParams',
        'KT128': 'KangarooTwelveParams', 'KT256': 'KangarooTwelveParams' },
    generateKey: { 'RSASSA-PKCS1-v1_5': 'RsaHashedKeyGenParams', 'RSA-PSS': 'RsaHashedKeyGenParams', 'RSA-OAEP': 'RsaHashedKeyGenParams',
        'ECDSA': 'EcKeyGenParams', 'ECDH': 'EcKeyGenParams', 'AES-CTR': 'AesKeyGenParams', 'AES-CBC': 'AesKeyGenParams', 'AES-GCM': 'AesKeyGenParams',
        'AES-KW': 'AesKeyGenParams', 'HMAC': 'HmacKeyGenParams', 'Ed25519': 'Algorithm', 'X25519': 'Algorithm', 'Ed448': 'Algorithm', 'X448': 'Algorithm',
        'ChaCha20-Poly1305': 'Algorithm', 'AES-OCB': 'AesKeyGenParams', 'KMAC128': 'KmacKeyGenParams', 'KMAC256': 'KmacKeyGenParams' },
    importKey: { 'RSASSA-PKCS1-v1_5': 'RsaHashedImportParams', 'RSA-PSS': 'RsaHashedImportParams', 'RSA-OAEP': 'RsaHashedImportParams',
        'ECDSA': 'EcKeyImportParams', 'ECDH': 'EcKeyImportParams', 'AES-CTR': 'Algorithm', 'AES-CBC': 'Algorithm', 'AES-GCM': 'Algorithm', 'AES-KW': 'Algorithm',
        'HMAC': 'HmacImportParams', 'HKDF': 'Algorithm', 'PBKDF2': 'Algorithm', 'Ed25519': 'Algorithm', 'X25519': 'Algorithm', 'Ed448': 'Algorithm', 'X448': 'Algorithm',
        'ChaCha20-Poly1305': 'Algorithm', 'AES-OCB': 'Algorithm', 'KMAC128': 'KmacImportParams', 'KMAC256': 'KmacImportParams' },
    sign: { 'RSASSA-PKCS1-v1_5': 'Algorithm', 'RSA-PSS': 'RsaPssParams', 'ECDSA': 'EcdsaParams', 'HMAC': 'Algorithm', 'Ed25519': 'Algorithm', 'Ed448': 'Ed448Params', 'KMAC128': 'KmacParams', 'KMAC256': 'KmacParams' },
    encrypt: { 'RSA-OAEP': 'RsaOaepParams', 'AES-CTR': 'AesCtrParams', 'AES-CBC': 'AesCbcParams', 'AES-GCM': 'AesGcmParams', 'ChaCha20-Poly1305': 'AeadParams', 'AES-OCB': 'AeadParams' },
    deriveBits: { 'ECDH': 'EcdhKeyDeriveParams', 'X25519': 'EcdhKeyDeriveParams', 'X448': 'EcdhKeyDeriveParams', 'HKDF': 'HkdfParams', 'PBKDF2': 'Pbkdf2Params' },
    keyLength: { 'AES-CTR': 'AesDerivedKeyParams', 'AES-CBC': 'AesDerivedKeyParams', 'AES-GCM': 'AesDerivedKeyParams', 'AES-KW': 'AesDerivedKeyParams',
        'HMAC': 'HmacImportParams', 'HKDF': 'Algorithm', 'PBKDF2': 'Algorithm', 'ChaCha20-Poly1305': 'Algorithm', 'AES-OCB': 'AesDerivedKeyParams',
        'KMAC128': 'KmacImportParams', 'KMAC256': 'KmacImportParams' },
    wrapKey: { 'AES-KW': 'Algorithm' },
    encapsulate: { 'ML-KEM-512': 'Algorithm', 'ML-KEM-768': 'Algorithm', 'ML-KEM-1024': 'Algorithm', 'MLKEM768-X25519': 'Algorithm', 'MLKEM768-P256': 'Algorithm', 'MLKEM1024-P384': 'Algorithm' }
};
REG.decapsulate = REG.encapsulate;
['MLKEM768-X25519', 'MLKEM768-P256', 'MLKEM1024-P384', 'ML-KEM-512', 'ML-KEM-768', 'ML-KEM-1024', 'ML-DSA-44', 'ML-DSA-65', 'ML-DSA-87'].forEach(function (n) { REG.generateKey[n] = 'Algorithm'; REG.importKey[n] = 'Algorithm'; });
['ML-DSA-44', 'ML-DSA-65', 'ML-DSA-87'].forEach(function (n) { REG.sign[n] = 'Ed448Params'; });
REG.exportKey = REG.importKey;
REG.verify = REG.sign;
REG.decrypt = REG.encrypt;
REG.unwrapKey = REG.wrapKey;
function normalize(alg, op) {
    if (typeof alg === 'string') return normalize({ name: alg }, op);
    if (alg === null || (typeof alg !== 'object' && typeof alg !== 'function')) throw new TypeError('Algorithm: not an object or a string');
    if (!('name' in alg) || alg.name === undefined) throw new TypeError("Algorithm: member 'name' is required");
    var name = String(alg.name), table = REG[op], canon = null;
    for (var k in table) if (k.toUpperCase() === name.toUpperCase()) { canon = k; break; }
    if (!canon) throw DE('NotSupportedError', 'Unrecognized algorithm name');
    var out = { name: canon }, fields = DICTS[table[canon]].slice().sort(function (a, b) { return a[0] < b[0] ? -1 : 1; });
    for (var i = 0; i < fields.length; i++) {
        var f = fields[i], v = alg[f[0]];
        if (v === undefined) {
            if (f[2]) throw new TypeError("Algorithm: member '" + f[0] + "' is required");
            continue;
        }
        switch (f[1]) {
        case 'buffer': out[f[0]] = bytesOf(v, f[0]); break;
        case 'octet': out[f[0]] = enforceRange(v, 255, f[0]); break;
        case 'ushort': out[f[0]] = enforceRange(v, 65535, f[0]); break;
        case 'ulong': out[f[0]] = enforceRange(v, 4294967295, f[0]); break;
        case 'string': out[f[0]] = String(v); break;
        case 'bigint':
            if (!(v instanceof Uint8Array)) throw new TypeError(f[0] + ' must be a Uint8Array');
            out[f[0]] = new Uint8Array(v);
            break;
        case 'key':
            if (!isKey(v)) throw new TypeError(f[0] + ' must be a CryptoKey');
            out[f[0]] = v;
            break;
        case 'hash': out[f[0]] = normalize(v, 'digest'); break;
        }
    }
    return out;
}

/* ---- usages ---- */
function checkUsages(usages, allowed) {
    for (var i = 0; i < usages.length; i++) if (allowed.indexOf(usages[i]) < 0) throw DE('SyntaxError', 'Cannot create a key using the specified key usages.');
}
var USAGES = ['encrypt', 'decrypt', 'sign', 'verify', 'deriveKey', 'deriveBits', 'wrapKey', 'unwrapKey'];
function usagesArg(u) {
    if (u === null || typeof u !== 'object' || typeof u[Symbol.iterator] !== 'function') throw new TypeError('keyUsages must be a sequence');
    var out = [];
    for (var x of u) {
        var s = String(x);
        if (USAGES.indexOf(s) < 0 && ['encapsulateKey', 'encapsulateBits', 'decapsulateKey', 'decapsulateBits'].indexOf(s) < 0) throw new TypeError("'" + s + "' is not a valid KeyUsage");
        if (out.indexOf(s) < 0) out.push(s);
    }
    return out;
}
function needUsage(K, u) { if (K.usages.indexOf(u) < 0) throw DE('InvalidAccessError', 'key does not support ' + u); }
function needAlg(K, name) { if (K.algorithm.name !== name) throw DE('InvalidAccessError', 'key algorithm does not match'); }

/* ---- JWK helpers ---- */
function jwkCommon(jwk, kty, extractable, usages, useWanted) {
    if (jwk.kty !== kty) throw DE('DataError', "JWK 'kty' must be " + kty);
    if (usages.length && jwk.use !== undefined && jwk.use !== useWanted) throw DE('DataError', "JWK 'use' is not " + useWanted);
    if (jwk.key_ops !== undefined) {
        if (!Array.isArray(jwk.key_ops)) throw DE('DataError', 'bad key_ops');
        var seen = {};
        for (var i = 0; i < jwk.key_ops.length; i++) {
            if (seen[jwk.key_ops[i]]) throw DE('DataError', 'duplicate key_ops');
            seen[jwk.key_ops[i]] = 1;
        }
        for (i = 0; i < usages.length; i++) if (jwk.key_ops.indexOf(usages[i]) < 0) throw DE('DataError', "JWK 'key_ops' does not contain the usages");
    }
    if (jwk.ext === false && extractable) throw DE('DataError', "JWK 'ext' is false");
}
function jwkDict(v) {
    if (v === null || typeof v !== 'object') throw new TypeError('JsonWebKey must be an object');
    var o = {};
    ['kty', 'use', 'alg', 'crv', 'x', 'y', 'd', 'n', 'e', 'p', 'q', 'dp', 'dq', 'qi', 'k', 'pub', 'priv'].forEach(function (k) { if (v[k] !== undefined) o[k] = String(v[k]); });
    if (v.key_ops !== undefined) { if (v.key_ops === null || typeof v.key_ops !== 'object') throw new TypeError('key_ops must be a sequence'); o.key_ops = Array.from(v.key_ops).map(String); }
    if (v.ext !== undefined) o.ext = !!v.ext;
    if (v.oth !== undefined) o.oth = v.oth;
    return o;
}
function hashSuffix(h) { return h === 'SHA-1' ? '1' : h.slice(4); }

/* ---- algorithms ---- */
var ALG = {};

/* AES */
function aesAlg(name, usages) {
    return {
        usages: usages,
        generate: function (a, ext, us) {
            checkUsages(us, usages);
            if ([128, 192, 256].indexOf(a.length) < 0) throw DE('OperationError', 'AES key length must be 128, 192 or 256');
            return makeKey('secret', ext, { name: name, length: a.length }, us, new Uint8Array(N.random(a.length / 8)));
        },
        importKey: function (fmt, data, a, ext, us) {
            checkUsages(us, usages);
            var k;
            if (fmt === 'raw-secret' || (fmt === 'raw' && name !== 'AES-OCB')) k = data;
            else if (fmt === 'jwk') {
                jwkCommon(data, 'oct', ext, us, 'enc');
                if (data.k === undefined) throw DE('DataError', "JWK 'k' is missing");
                k = unb64u(data.k);
                var want = 'A' + (k.length * 8) + name.slice(4);
                if ([16, 24, 32].indexOf(k.length) >= 0 && data.alg !== undefined && data.alg !== want) throw DE('DataError', "JWK 'alg' does not match");
            } else throw DE('NotSupportedError', 'format not supported');
            if ([16, 24, 32].indexOf(k.length) < 0) throw DE('DataError', 'AES key data must be 128, 192 or 256 bits');
            return makeKey('secret', ext, { name: name, length: k.length * 8 }, us, k);
        },
        exportKey: function (fmt, K) {
            if (fmt === 'raw-secret' || (fmt === 'raw' && name !== 'AES-OCB')) return ab(K.handle);
            if (fmt === 'jwk') return { kty: 'oct', k: b64u(K.handle), alg: 'A' + (K.handle.length * 8) + name.slice(4), key_ops: K.usages.slice(), ext: K.extractable };
            throw DE('NotSupportedError', 'format not supported');
        },
        keyLength: function (a) {
            if ([128, 192, 256].indexOf(a.length) < 0) throw DE('OperationError', 'AES key length must be 128, 192 or 256');
            return a.length;
        }
    };
}
ALG['AES-CBC'] = aesAlg('AES-CBC', ['encrypt', 'decrypt', 'wrapKey', 'unwrapKey']);
ALG['AES-CBC'].encrypt = function (a, K, d) {
    if (a.iv.length !== 16) throw DE('OperationError', 'iv must be 16 bytes');
    var r = N.aes('cbc', true, ab(K.handle), ab(a.iv), ab(d));
    if (!r) throw DE('OperationError', 'encryption failed');
    return r;
};
ALG['AES-CBC'].decrypt = function (a, K, d) {
    if (a.iv.length !== 16) throw DE('OperationError', 'iv must be 16 bytes');
    var r = N.aes('cbc', false, ab(K.handle), ab(a.iv), ab(d));
    if (!r) throw DE('OperationError', 'decryption failed');
    return r;
};
ALG['AES-GCM'] = aesAlg('AES-GCM', ['encrypt', 'decrypt', 'wrapKey', 'unwrapKey']);
function gcm(enc) {
    return function (a, K, d) {
        var tl = a.tagLength === undefined ? 128 : a.tagLength;
        if ([32, 64, 96, 104, 112, 120, 128].indexOf(tl) < 0) throw DE('OperationError', 'invalid tagLength');
        if (a.iv.length === 0) throw DE('OperationError', 'iv must not be empty');
        if (!enc && d.length < tl / 8) throw DE('OperationError', 'data too short');
        var r = N.aes('gcm', enc, ab(K.handle), ab(a.iv), ab(d), a.additionalData ? ab(a.additionalData) : new ArrayBuffer(0), tl);
        if (!r) throw DE('OperationError', enc ? 'encryption failed' : 'decryption failed');
        return r;
    };
}
ALG['AES-GCM'].encrypt = gcm(true);
ALG['AES-GCM'].decrypt = gcm(false);
ALG['AES-CTR'] = aesAlg('AES-CTR', ['encrypt', 'decrypt', 'wrapKey', 'unwrapKey']);
/* (CTR: the counter's low `length` bits counting, the rest fixed; blocks through AES-ECB) */
function ctr(a, K, d) {
    if (a.counter.length !== 16) throw DE('OperationError', 'counter must be 16 bytes');
    if (a.length === 0 || a.length > 128) throw DE('OperationError', 'counter length must be 1 to 128');
    var nb = Math.ceil(d.length / 16);
    if (nb === 0) return new ArrayBuffer(0);
    if (a.length < 64 && nb > Math.pow(2, a.length)) throw DE('OperationError', 'counter would wrap');
    var c0 = bigOf(a.counter), L = BigInt(a.length), mask = (1n << L) - 1n;
    var blocks = new Uint8Array(nb * 16);
    for (var i = 0; i < nb; i++) {
        var cv = (c0 & ~mask) | ((c0 + BigInt(i)) & mask);
        blocks.set(bytesBE(cv & ((1n << 128n) - 1n), 16), 16 * i);
    }
    var ks = new Uint8Array(N.aes('ecb', true, ab(K.handle), new ArrayBuffer(0), ab(blocks)));
    var out = new Uint8Array(d.length);
    for (var j = 0; j < d.length; j++) out[j] = d[j] ^ ks[j];
    return out.buffer;
}
ALG['AES-CTR'].encrypt = ctr;
ALG['AES-CTR'].decrypt = ctr;
ALG['AES-KW'] = aesAlg('AES-KW', ['wrapKey', 'unwrapKey']);
/* (RFC 3394 key wrap) */
function ecb(k, enc, b) { return new Uint8Array(N.aes('ecb', enc, ab(k), new ArrayBuffer(0), ab(b))); }
ALG['AES-KW'].wrap = function (a, K, d) {
    if (d.length % 8 || d.length < 16) throw DE('OperationError', 'AES-KW data must be a multiple of 8 bytes, at least 16');
    var n = d.length / 8, A = new Uint8Array([0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6]), Rr = [];
    for (var i = 0; i < n; i++) Rr.push(d.slice(8 * i, 8 * i + 8));
    for (var j = 0; j < 6; j++) for (i = 0; i < n; i++) {
        var B = ecb(K.handle, true, concat(A, Rr[i])), t = bytesBE(BigInt(n * j + i + 1), 8);
        A = B.slice(0, 8);
        for (var q = 0; q < 8; q++) A[q] ^= t[q];
        Rr[i] = B.slice(8);
    }
    return concat.apply(null, [A].concat(Rr)).buffer;
};
ALG['AES-KW'].unwrap = function (a, K, d) {
    if (d.length % 8 || d.length < 24) throw DE('OperationError', 'AES-KW data must be a multiple of 8 bytes, at least 24');
    var n = d.length / 8 - 1, A = d.slice(0, 8), Rr = [];
    for (var i = 0; i < n; i++) Rr.push(d.slice(8 * (i + 1), 8 * (i + 2)));
    for (var j = 5; j >= 0; j--) for (i = n - 1; i >= 0; i--) {
        var t = bytesBE(BigInt(n * j + i + 1), 8), At = A.slice();
        for (var q = 0; q < 8; q++) At[q] ^= t[q];
        var B = ecb(K.handle, false, concat(At, Rr[i]));
        A = B.slice(0, 8); Rr[i] = B.slice(8);
    }
    for (q = 0; q < 8; q++) if (A[q] !== 0xa6) throw DE('OperationError', 'AES-KW integrity check failed');
    return concat.apply(null, Rr).buffer;
};
/* ChaCha20-Poly1305 */
ALG['ChaCha20-Poly1305'] = {
    usages: ['encrypt', 'decrypt', 'wrapKey', 'unwrapKey'],
    generate: function (a, ext, us) { checkUsages(us, this.usages); return makeKey('secret', ext, { name: 'ChaCha20-Poly1305' }, us, new Uint8Array(N.random(32))); },
    importKey: function (fmt, data, a, ext, us) {
        checkUsages(us, this.usages);
        var k;
        if (fmt === 'raw-secret') k = data;
        else if (fmt === 'jwk') {
            jwkCommon(data, 'oct', ext, us, 'enc');
            if (data.k === undefined) throw DE('DataError', "JWK 'k' is missing");
            k = unb64u(data.k);
            if (data.alg !== undefined && data.alg !== 'C20P') throw DE('DataError', "JWK 'alg' does not match");
        } else throw DE('NotSupportedError', 'format not supported');
        if (k.length !== 32) throw DE('DataError', 'ChaCha20-Poly1305 keys are 256 bits');
        return makeKey('secret', ext, { name: 'ChaCha20-Poly1305' }, us, k);
    },
    exportKey: function (fmt, K) {
        if (fmt === 'raw-secret') return ab(K.handle);
        if (fmt === 'jwk') return { kty: 'oct', k: b64u(K.handle), alg: 'C20P', key_ops: K.usages.slice(), ext: K.extractable };
        throw DE('NotSupportedError', 'format not supported');
    },
    keyLength: function () { return 256; }
};
['encrypt', 'decrypt'].forEach(function (op) {
    ALG['ChaCha20-Poly1305'][op] = function (a, K, d) {
        if (a.iv.length !== 12) throw DE('OperationError', 'iv must be 12 bytes');
        if (a.tagLength !== undefined && a.tagLength !== 128) throw DE('OperationError', 'tagLength must be 128');
        var r = N.aes('chacha', op === 'encrypt', ab(K.handle), ab(a.iv), ab(d), a.additionalData ? ab(a.additionalData) : new ArrayBuffer(0), 128);
        if (!r) throw DE('OperationError', 'operation failed');
        return r;
    };
});

/* KMAC128 / KMAC256 */
function kmacAlg(name) {
    var rate = name === 'KMAC128' ? 168 : 136, dflt = name === 'KMAC128' ? 128 : 256, jalg = name === 'KMAC128' ? 'K128' : 'K256';
    return {
        usages: ['sign', 'verify'],
        generate: function (a, ext, us) {
            checkUsages(us, this.usages);
            var len = a.length === undefined ? dflt : a.length;
            if (len % 8) throw DE('NotSupportedError', 'length must be a multiple of 8');
            if (len === 0) throw DE('OperationError', 'length must not be 0');
            return makeKey('secret', ext, { name: name, length: len }, us, new Uint8Array(N.random(len / 8)));
        },
        importKey: function (fmt, data, a, ext, us) {
            checkUsages(us, this.usages);
            var k;
            if (fmt === 'raw-secret') k = data;
            else if (fmt === 'jwk') {
                jwkCommon(data, 'oct', ext, us, 'sig');
                if (data.k === undefined) throw DE('DataError', "JWK 'k' is missing");
                k = unb64u(data.k);
                if (data.alg !== undefined && data.alg !== jalg) throw DE('DataError', "JWK 'alg' does not match");
            } else throw DE('NotSupportedError', 'format not supported');
            var len = k.length * 8;
            if (a.length !== undefined) {
                if (a.length > len || a.length <= len - 8) throw DE('DataError', 'length does not match the key data');
                len = a.length;
            }
            return makeKey('secret', ext, { name: name, length: len }, us, k);
        },
        exportKey: function (fmt, K) {
            if (fmt === 'raw-secret') return ab(K.handle);
            if (fmt === 'jwk') return { kty: 'oct', k: b64u(K.handle), alg: jalg, key_ops: K.usages.slice(), ext: K.extractable };
            throw DE('NotSupportedError', 'format not supported');
        },
        sign: function (a, K, d) {
            if (a.outputLength % 8) throw DE('NotSupportedError', 'outputLength must be a multiple of 8');
            return kmac(rate, K.handle, d, a.outputLength, a.customization || new Uint8Array(0)).buffer;
        },
        verify: function (a, K, sig, d) {
            if (a.outputLength % 8) throw DE('NotSupportedError', 'outputLength must be a multiple of 8');
            return eq(kmac(rate, K.handle, d, a.outputLength, a.customization || new Uint8Array(0)), sig);
        },
        keyLength: function (a) { return a.length === undefined ? dflt : a.length; }
    };
}
ALG.KMAC128 = kmacAlg('KMAC128');
ALG.KMAC256 = kmacAlg('KMAC256');

/* AES-OCB (RFC 7253) over AES-ECB */
var M128 = (1n << 128n) - 1n;
function ocbDouble(x) { var r = (x << 1n) & M128; return (x >> 127n) ? r ^ 0x87n : r; }
function ntz(i) { var n = 0; while (!(i & 1)) { i >>>= 1; n++; } return n; }
function ocbSetup(k, nonce, taglen) {
    var E = function (x) { return bigOf(ecb(k, true, bytesBE(x, 16))); };
    var Ls = E(0n), Ld = ocbDouble(Ls), L = [ocbDouble(Ld)];
    var Nn = (BigInt(taglen % 128) << 121n) | (1n << BigInt(8 * nonce.length)) | bigOf(nonce);
    var bottom = Number(Nn & 63n);
    var Ktop = E(Nn & ~63n);
    var stretch = (Ktop << 64n) | ((Ktop >> 64n) ^ ((Ktop >> 56n) & ((1n << 64n) - 1n)));
    var off0 = (stretch >> BigInt(64 - bottom)) & M128;
    return { E: E, D: function (x) { return bigOf(ecb(k, false, bytesBE(x, 16))); }, Ls: Ls, Ld: Ld, L: L, off0: off0 };
}
function ocbL(c, i) { while (c.L.length <= i) c.L.push(ocbDouble(c.L[c.L.length - 1])); return c.L[i]; }
function ocbHash(c, A) {
    var sum = 0n, off = 0n, m = Math.floor(A.length / 16);
    for (var i = 1; i <= m; i++) { off ^= ocbL(c, ntz(i)); sum ^= c.E(bigOf(A.subarray(16 * (i - 1), 16 * i)) ^ off); }
    if (A.length % 16) {
        off ^= c.Ls;
        var pb = new Uint8Array(16); pb.set(A.subarray(16 * m)); pb[A.length - 16 * m] = 0x80;
        sum ^= c.E(bigOf(pb) ^ off);
    }
    return sum;
}
function ocb(enc, k, nonce, A, data, taglen) {
    var tb = taglen / 8;
    if (!enc && data.length < tb) throw DE('OperationError', 'data too short');
    var c = ocbSetup(k, nonce, taglen), P = enc ? data : data.subarray(0, data.length - tb);
    var m = Math.floor(P.length / 16), off = c.off0, sum = 0n, out = new Uint8Array(P.length);
    for (var i = 1; i <= m; i++) {
        off ^= ocbL(c, ntz(i));
        var blk = bigOf(P.subarray(16 * (i - 1), 16 * i)), r;
        if (enc) { r = c.E(blk ^ off) ^ off; sum ^= blk; }
        else { r = c.D(blk ^ off) ^ off; sum ^= r; }
        out.set(bytesBE(r, 16), 16 * (i - 1));
    }
    var rem = P.length - 16 * m;
    if (rem) {
        off ^= c.Ls;
        var pad = bytesBE(c.E(off), 16), tail = new Uint8Array(rem);
        for (var j = 0; j < rem; j++) tail[j] = P[16 * m + j] ^ pad[j];
        out.set(tail, 16 * m);
        var plain = enc ? P.subarray(16 * m) : tail, pb = new Uint8Array(16);
        pb.set(plain); pb[rem] = 0x80;
        sum ^= bigOf(pb);
    }
    var tag = bytesBE(c.E(sum ^ off ^ c.Ld) ^ ocbHash(c, A), 16).subarray(0, tb);
    if (enc) return concat(out, tag).buffer;
    if (!eq(tag, data.subarray(data.length - tb))) throw DE('OperationError', 'decryption failed');
    return out.buffer;
}
ALG['AES-OCB'] = aesAlg('AES-OCB', ['encrypt', 'decrypt', 'wrapKey', 'unwrapKey']);
ALG['AES-OCB'].rawSecretOnly = true;
['encrypt', 'decrypt'].forEach(function (op) {
    ALG['AES-OCB'][op] = function (a, K, d) {
        if (a.iv.length > 15 || a.iv.length === 0) throw DE('OperationError', 'iv must be 1 to 15 bytes');
        var tl = a.tagLength === undefined ? 128 : a.tagLength;
        if ([64, 96, 128].indexOf(tl) < 0) throw DE('OperationError', 'invalid tagLength');
        return ocb(op === 'encrypt', K.handle, a.iv, a.additionalData || new Uint8Array(0), d, tl);
    };
});

/* HMAC */
var BLOCK = { 'SHA-1': 512, 'SHA-256': 512, 'SHA-384': 1024, 'SHA-512': 1024, 'SHA3-256': 1088, 'SHA3-384': 832, 'SHA3-512': 576 };
ALG.HMAC = {
    usages: ['sign', 'verify'],
    generate: function (a, ext, us) {
        checkUsages(us, this.usages);
        var len = a.length === undefined ? BLOCK[a.hash.name] : a.length;
        if (len === 0) throw DE('OperationError', 'HMAC key length must not be 0');
        var k = new Uint8Array(N.random(Math.ceil(len / 8)));
        if (len % 8) k[k.length - 1] &= (0xff << (8 - len % 8)) & 0xff;
        return makeKey('secret', ext, { name: 'HMAC', hash: { name: a.hash.name }, length: len }, us, k);
    },
    importKey: function (fmt, data, a, ext, us) {
        checkUsages(us, this.usages);
        var k;
        if (fmt === 'raw' || fmt === 'raw-secret') k = data;
        else if (fmt === 'jwk') {
            jwkCommon(data, 'oct', ext, us, 'sig');
            if (data.k === undefined) throw DE('DataError', "JWK 'k' is missing");
            k = unb64u(data.k);
            var want = /^SHA3/.test(a.hash.name) ? null : 'HS' + hashSuffix(a.hash.name);
            if (data.alg !== undefined && want && data.alg !== want) throw DE('DataError', "JWK 'alg' does not match");
        } else throw DE('NotSupportedError', 'format not supported');
        var len = k.length * 8;
        if (len === 0) throw DE('DataError', 'HMAC key data must not be empty');
        if (a.length !== undefined) {
            if (a.length > len || a.length <= len - 8) throw DE('DataError', 'HMAC length does not match the key data');
            len = a.length;
        }
        return makeKey('secret', ext, { name: 'HMAC', hash: { name: a.hash.name }, length: len }, us, k);
    },
    exportKey: function (fmt, K) {
        if (fmt === 'raw' || fmt === 'raw-secret') return ab(K.handle);
        if (fmt === 'jwk') {
            var j = { kty: 'oct', k: b64u(K.handle), key_ops: K.usages.slice(), ext: K.extractable };
            if (!/^SHA3/.test(K.algorithm.hash.name)) j.alg = 'HS' + hashSuffix(K.algorithm.hash.name);
            return j;
        }
        throw DE('NotSupportedError', 'format not supported');
    },
    sign: function (a, K, d) {
        var r = N.hmac(K.algorithm.hash.name, ab(K.handle), ab(d));
        if (!r) throw DE('OperationError', 'HMAC failed');
        return r;
    },
    verify: function (a, K, sig, d) {
        var r = N.hmac(K.algorithm.hash.name, ab(K.handle), ab(d));
        return !!r && eq(new Uint8Array(r), sig);
    },
    keyLength: function (a) {
        if (a.length === undefined) return BLOCK[a.hash.name];
        if (a.length === 0) throw new TypeError('HMAC length must not be 0');
        return a.length;
    }
};

/* RSA (handles: {der: PKCS#1 DER, priv, n, e, ...components}) */
function rsaParsePriv(der) {
    var top = derRead(der, 0);
    if (top.tag !== 0x30) throw DE('DataError', 'bad RSAPrivateKey');
    var c = derChildren(der, top);
    if (c.length < 9) throw DE('DataError', 'bad RSAPrivateKey');
    var names = ['n', 'e', 'd', 'p', 'q', 'dp', 'dq', 'qi'], o = {};
    for (var i = 0; i < 8; i++) o[names[i]] = derIntBytes(c[i + 1]).slice();
    return o;
}
function rsaParsePub(der) {
    var top = derRead(der, 0);
    if (top.tag !== 0x30 || top.next !== der.length) throw DE('DataError', 'bad RSAPublicKey');
    var c = derChildren(der, top);
    if (c.length !== 2) throw DE('DataError', 'bad RSAPublicKey');
    return { n: derIntBytes(c[0]).slice(), e: derIntBytes(c[1]).slice() };
}
function rsaPrivDer(o) { return derSeq(derInt(new Uint8Array([0])), derInt(o.n), derInt(o.e), derInt(o.d), derInt(o.p), derInt(o.q), derInt(o.dp), derInt(o.dq), derInt(o.qi)); }
function rsaPubDer(o) { return derSeq(derInt(o.n), derInt(o.e)); }
function bitLen(u) { var i = 0; while (i < u.length && u[i] === 0) i++; if (i === u.length) return 0; return (u.length - i - 1) * 8 + (32 - Math.clz32(u[i])); }
function rsaAlg(name, pubUses, privUses) {
    var all = pubUses.concat(privUses);
    function keyAlg(a, n, e) { return { name: name, modulusLength: bitLen(n), publicExponent: (function () { var i = 0; while (i < e.length - 1 && e[i] === 0) i++; return e.slice(i); })(), hash: { name: a.hash.name } }; }
    function jwkAlg(h) {
        if (name === 'RSASSA-PKCS1-v1_5') return 'RS' + hashSuffix(h);
        if (name === 'RSA-PSS') return 'PS' + hashSuffix(h);
        return h === 'SHA-1' ? 'RSA-OAEP' : 'RSA-OAEP-' + h.slice(4);
    }
    return {
        usages: all, pubUsages: pubUses,
        publicHandle: function (h) { return { pub: h.pub, der: rsaPubDer(h.pub) }; },
        generate: function (a, ext, us) {
            checkUsages(us, all);
            var e = a.publicExponent, ev = bigOf(e);
            if (ev !== 3n && ev !== 65537n) throw DE('OperationError', 'unsupported public exponent');
            if (a.modulusLength < 256 || a.modulusLength % 8 || a.modulusLength > 16384) throw DE('OperationError', 'unsupported modulus length');
            var priUs = us.filter(function (u) { return privUses.indexOf(u) >= 0; }), pubUs = us.filter(function (u) { return pubUses.indexOf(u) >= 0; });
            if (!priUs.length) throw DE('SyntaxError', 'the private key needs a usage');
            var der0 = N.rsaGen(a.modulusLength, ab(e));
            if (!der0) throw DE('OperationError', 'key generation failed');
            var c = rsaParsePriv(new Uint8Array(der0));
            var al = keyAlg(a, c.n, c.e);
            return {
                publicKey: makeKey('public', true, al, pubUs, { pub: c, der: rsaPubDer(c) }),
                privateKey: makeKey('private', ext, al, priUs, { priv: c, pub: { n: c.n, e: c.e }, der: new Uint8Array(der0) })
            };
        },
        importKey: function (fmt, data, a, ext, us) {
            var c, priv;
            if (fmt === 'spki') {
                checkUsages(us, pubUses);
                var s = spkiRead(data);
                if (s.oid !== OID.rsa) throw DE('DataError', 'not an RSA key');
                c = rsaParsePub(s.key); priv = false;
            } else if (fmt === 'pkcs8') {
                checkUsages(us, privUses);
                var p = pkcs8Read(data);
                if (p.oid !== OID.rsa) throw DE('DataError', 'not an RSA key');
                c = rsaParsePriv(p.key); priv = true;
            } else if (fmt === 'jwk') {
                priv = data.d !== undefined;
                checkUsages(us, priv ? privUses : pubUses);
                jwkCommon(data, 'RSA', ext, us, name === 'RSA-OAEP' ? 'enc' : 'sig');
                if (data.alg !== undefined && data.alg !== jwkAlg(a.hash.name)) throw DE('DataError', "JWK 'alg' does not match");
                if (data.n === undefined || data.e === undefined) throw DE('DataError', 'JWK is missing n or e');
                c = { n: unb64u(data.n), e: unb64u(data.e) };
                if (priv) {
                    ['d', 'p', 'q', 'dp', 'dq', 'qi'].forEach(function (k) { if (data[k] === undefined) throw DE('DataError', 'JWK is missing ' + k); c[k] = unb64u(data[k]); });
                    if (data.oth !== undefined) throw DE('NotSupportedError', 'multi-prime RSA keys are not supported');
                }
            } else throw DE('NotSupportedError', 'format not supported');
            if (priv && !us.length) throw DE('SyntaxError', 'a private key needs a usage');
            var derk = priv ? rsaPrivDer(c) : rsaPubDer(c);
            if (!N.rsaCheck(ab(derk), priv)) throw DE('DataError', 'invalid RSA key');
            var al = keyAlg(a, c.n, c.e);
            return makeKey(priv ? 'private' : 'public', ext, al, us, priv ? { priv: c, pub: { n: c.n, e: c.e }, der: derk } : { pub: c, der: derk });
        },
        exportKey: function (fmt, K) {
            var h = K.handle;
            var algId = derSeq(derOid(OID.rsa), DER_NULL);
            if (fmt === 'spki') { if (K.type !== 'public') throw DE('InvalidAccessError', 'spki is for public keys'); return ab(spkiWrap(algId, rsaPubDer(h.pub))); }
            if (fmt === 'pkcs8') { if (K.type !== 'private') throw DE('InvalidAccessError', 'pkcs8 is for private keys'); return ab(pkcs8Wrap(algId, rsaPrivDer(h.priv))); }
            if (fmt === 'jwk') {
                var j = { kty: 'RSA', alg: jwkAlg(K.algorithm.hash.name), n: b64u(h.pub.n), e: b64u(h.pub.e), key_ops: K.usages.slice(), ext: K.extractable };
                if (K.type === 'private') ['d', 'p', 'q', 'dp', 'dq', 'qi'].forEach(function (k) { j[k] = b64u(h.priv[k]); });
                return j;
            }
            throw DE('NotSupportedError', 'format not supported');
        }
    };
}
ALG['RSASSA-PKCS1-v1_5'] = rsaAlg('RSASSA-PKCS1-v1_5', ['verify'], ['sign']);
ALG['RSASSA-PKCS1-v1_5'].sign = function (a, K, d) {
    if (K.type !== 'private') throw DE('InvalidAccessError', 'not a private key');
    var r = N.rsa('sign15', ab(K.handle.der), K.algorithm.hash.name, ab(d));
    if (!r) throw DE('OperationError', 'signing failed');
    return r;
};
ALG['RSASSA-PKCS1-v1_5'].verify = function (a, K, sig, d) {
    if (K.type !== 'public') throw DE('InvalidAccessError', 'not a public key');
    return N.rsa('verify15', ab(K.handle.der), K.algorithm.hash.name, ab(d), ab(sig)) === true;
};
ALG['RSA-PSS'] = rsaAlg('RSA-PSS', ['verify'], ['sign']);
ALG['RSA-PSS'].sign = function (a, K, d) {
    if (K.type !== 'private') throw DE('InvalidAccessError', 'not a private key');
    var r = N.rsa('signPss', ab(K.handle.der), K.algorithm.hash.name, ab(d), new ArrayBuffer(0), a.saltLength);
    if (!r) throw DE('OperationError', 'signing failed');
    return r;
};
ALG['RSA-PSS'].verify = function (a, K, sig, d) {
    if (K.type !== 'public') throw DE('InvalidAccessError', 'not a public key');
    return N.rsa('verifyPss', ab(K.handle.der), K.algorithm.hash.name, ab(d), ab(sig), a.saltLength) === true;
};
ALG['RSA-OAEP'] = rsaAlg('RSA-OAEP', ['encrypt', 'wrapKey'], ['decrypt', 'unwrapKey']);
ALG['RSA-OAEP'].encrypt = function (a, K, d) {
    if (K.type !== 'public') throw DE('InvalidAccessError', 'not a public key');
    var r = N.rsa('encOaep', ab(K.handle.der), K.algorithm.hash.name, ab(d), a.label ? ab(a.label) : new ArrayBuffer(0));
    if (!r) throw DE('OperationError', 'encryption failed');
    return r;
};
ALG['RSA-OAEP'].decrypt = function (a, K, d) {
    if (K.type !== 'private') throw DE('InvalidAccessError', 'not a private key');
    var r = N.rsa('decOaep', ab(K.handle.der), K.algorithm.hash.name, ab(d), a.label ? ab(a.label) : new ArrayBuffer(0));
    if (!r) throw DE('OperationError', 'decryption failed');
    return r;
};

/* EC: handles {priv (scalar), pub (uncompressed point)} */
var CURVES = { 'P-256': 32, 'P-384': 48, 'P-521': 66 };
function ecAlg(name, pubUses, privUses) {
    var all = pubUses.concat(privUses);
    function checkCurve(c) { if (!CURVES[c]) throw DE('NotSupportedError', 'unsupported named curve'); }
    function uncompress(curve, pt) {
        if (pt.length === 2 * CURVES[curve] + 1 && pt[0] === 4) return pt;
        throw DE('DataError', 'invalid EC point');
    }
    return {
        usages: all, pubUsages: pubUses,
        publicHandle: function (h) { return { pub: h.pub }; },
        generate: function (a, ext, us) {
            checkCurve(a.namedCurve);
            checkUsages(us, all);
            var priUs = us.filter(function (u) { return privUses.indexOf(u) >= 0; }), pubUs = us.filter(function (u) { return pubUses.indexOf(u) >= 0; });
            if (!priUs.length) throw DE('SyntaxError', 'the private key needs a usage');
            var g = N.ecGen(a.namedCurve);
            if (!g) throw DE('OperationError', 'key generation failed');
            var al = { name: name, namedCurve: a.namedCurve };
            var pub = new Uint8Array(g[1]);
            return {
                publicKey: makeKey('public', true, al, pubUs, { pub: pub }),
                privateKey: makeKey('private', ext, al, priUs, { priv: new Uint8Array(g[0]), pub: pub })
            };
        },
        importKey: function (fmt, data, a, ext, us) {
            checkCurve(a.namedCurve);
            var curve = a.namedCurve, n = CURVES[curve], h, priv = false;
            if (fmt === 'raw' || fmt === 'raw-public') {
                checkUsages(us, pubUses);
                h = { pub: uncompress(curve, data) };
            } else if (fmt === 'spki') {
                checkUsages(us, pubUses);
                var s = spkiRead(data);
                if (s.oid !== OID.ec || !s.params || s.params.tag !== 6) throw DE('DataError', 'not an EC key');
                var c1 = curveOfOid(oidStr(s.params.bytes));
                if (!c1) throw DE('NotSupportedError', 'unsupported curve');
                if (c1 !== curve) throw DE('DataError', 'curve does not match');
                h = { pub: uncompress(curve, s.key) };
            } else if (fmt === 'pkcs8') {
                checkUsages(us, privUses);
                var p = pkcs8Read(data);
                if (p.oid !== OID.ec || !p.params || p.params.tag !== 6) throw DE('DataError', 'not an EC key');
                var c2 = curveOfOid(oidStr(p.params.bytes));
                if (!c2) throw DE('NotSupportedError', 'unsupported curve');
                if (c2 !== curve) throw DE('DataError', 'curve does not match');
                var ecp = derRead(p.key, 0);
                if (ecp.tag !== 0x30) throw DE('DataError', 'bad ECPrivateKey');
                var ch = derChildren(p.key, ecp);
                if (ch.length < 2 || ch[0].tag !== 2 || ch[1].tag !== 4) throw DE('DataError', 'bad ECPrivateKey');
                var d = ch[1].bytes.slice();
                if (d.length !== n) throw DE('DataError', 'bad private key length');
                var pubp = null;
                for (var i = 2; i < ch.length; i++) {
                    if (ch[i].tag === 0xa0) {
                        var po = derRead(p.key, ch[i].start, ch[i].end);
                        if (po.tag !== 6 || curveOfOid(oidStr(po.bytes)) !== curve) throw DE('DataError', 'curve does not match');
                    }
                    if (ch[i].tag === 0xa1) { var bs = derRead(p.key, ch[i].start, ch[i].end); pubp = bs.bytes.subarray(1).slice(); }
                }
                var computed = N.ecPublic(curve, ab(d));
                if (!computed) throw DE('DataError', 'invalid private key');
                computed = new Uint8Array(computed);
                if (pubp && !eq(pubp, computed)) throw DE('DataError', 'public key does not match');
                h = { priv: d, pub: computed };
                priv = true;
            } else if (fmt === 'jwk') {
                priv = data.d !== undefined;
                checkUsages(us, priv ? privUses : pubUses);
                jwkCommon(data, 'EC', ext, us, name === 'ECDSA' ? 'sig' : 'enc');
                if (data.crv !== curve) throw DE('DataError', "JWK 'crv' does not match");
                if (name === 'ECDSA' && data.alg !== undefined && data.alg !== { 'P-256': 'ES256', 'P-384': 'ES384', 'P-521': 'ES512' }[curve]) throw DE('DataError', "JWK 'alg' does not match");
                if (data.x === undefined || data.y === undefined) throw DE('DataError', 'JWK is missing x or y');
                var x = unb64u(data.x), y = unb64u(data.y);
                if (x.length !== n || y.length !== n) throw DE('DataError', 'bad coordinate length');
                var pt = concat(new Uint8Array([4]), x, y);
                if (priv) {
                    var dd = unb64u(data.d);
                    if (dd.length !== n) throw DE('DataError', 'bad private key length');
                    var cp = N.ecPublic(curve, ab(dd));
                    if (!cp || !eq(new Uint8Array(cp), pt)) throw DE('DataError', 'public key does not match');
                    h = { priv: dd, pub: pt };
                } else h = { pub: pt };
            } else throw DE('NotSupportedError', 'format not supported');
            if (!priv && !N.ecCheck(curve, ab(h.pub))) throw DE('DataError', 'invalid EC public key');
            if (priv && !us.length) throw DE('SyntaxError', 'a private key needs a usage');
            return makeKey(priv ? 'private' : 'public', ext, { name: name, namedCurve: curve }, us, h);
        },
        exportKey: function (fmt, K) {
            var curve = K.algorithm.namedCurve, h = K.handle, n = CURVES[curve];
            var algId = derSeq(derOid(OID.ec), derOid(OID[curve]));
            if (fmt === 'raw' || fmt === 'raw-public') { if (K.type !== 'public') throw DE('InvalidAccessError', 'raw is for public keys'); return ab(h.pub); }
            if (fmt === 'spki') { if (K.type !== 'public') throw DE('InvalidAccessError', 'spki is for public keys'); return ab(spkiWrap(algId, h.pub)); }
            if (fmt === 'pkcs8') {
                if (K.type !== 'private') throw DE('InvalidAccessError', 'pkcs8 is for private keys');
                var ecpk = derSeq(derInt(new Uint8Array([1])), der(0x04, h.priv), der(0xa1, der(0x03, concat(new Uint8Array([0]), h.pub))));
                return ab(pkcs8Wrap(algId, ecpk));
            }
            if (fmt === 'jwk') {
                var j = { kty: 'EC', crv: curve, x: b64u(h.pub.subarray(1, 1 + n)), y: b64u(h.pub.subarray(1 + n)), key_ops: K.usages.slice(), ext: K.extractable };
                if (K.type === 'private') j.d = b64u(h.priv);
                return j;
            }
            throw DE('NotSupportedError', 'format not supported');
        }
    };
}
ALG.ECDSA = ecAlg('ECDSA', ['verify'], ['sign']);
ALG.ECDSA.sign = function (a, K, d) {
    if (K.type !== 'private') throw DE('InvalidAccessError', 'not a private key');
    var r = N.ecdsa(true, K.algorithm.namedCurve, a.hash.name, ab(K.handle.priv), ab(d));
    if (!r) throw DE('OperationError', 'signing failed');
    return r;
};
ALG.ECDSA.verify = function (a, K, sig, d) {
    if (K.type !== 'public') throw DE('InvalidAccessError', 'not a public key');
    if (sig.length !== 2 * CURVES[K.algorithm.namedCurve]) return false;
    return N.ecdsa(false, K.algorithm.namedCurve, a.hash.name, ab(K.handle.pub), ab(d), ab(sig)) === true;
};
ALG.ECDH = ecAlg('ECDH', [], ['deriveKey', 'deriveBits']);
function ecdhBits(curveOf, isOkp) {
    return function (a, K, length) {
        if (K.type !== 'private') throw DE('InvalidAccessError', 'not a private key');
        var P = keyOf(a.public);
        if (P.type !== 'public') throw DE('InvalidAccessError', 'public must be a public key');
        if (P.algorithm.name !== K.algorithm.name) throw DE('InvalidAccessError', 'public key algorithm does not match');
        if (!isOkp && P.algorithm.namedCurve !== K.algorithm.namedCurve) throw DE('InvalidAccessError', 'curves do not match');
        var s = N.ecdh(curveOf(K), ab(K.handle.priv), ab(P.handle.pub));
        if (!s) throw DE('OperationError', 'key agreement failed');
        s = new Uint8Array(s);
        if (isOkp && s.every(function (x) { return x === 0; })) throw DE('OperationError', 'all-zero shared secret');
        if (length === null || length === undefined) return s.buffer;
        if (length > s.length * 8) throw DE('OperationError', 'length is too large');
        var out = s.slice(0, Math.ceil(length / 8));
        if (length % 8) out[out.length - 1] &= (0xff << (8 - length % 8)) & 0xff;
        return out.buffer;
    };
}
ALG.ECDH.deriveBits = ecdhBits(function (K) { return K.algorithm.namedCurve; }, false);

/* OKP: Ed25519, Ed448, X25519, X448: handles {priv (seed / scalar), pub} */
var OKPLEN = { Ed25519: 32, X25519: 32, Ed448: 57, X448: 56 };
function okpAlg(name, pubUses, privUses) {
    var all = pubUses.concat(privUses), n = OKPLEN[name], ed = name[0] === 'E';
    function pubOf(priv) {
        if (name === 'Ed25519') return edPublic(ED25519, priv);
        if (name === 'Ed448') return edPublic(ED448, priv);
        var r = N.ecPublic(name, ab(priv));
        if (!r) throw DE('DataError', 'invalid private key');
        return new Uint8Array(r);
    }
    return {
        usages: all, pubUsages: pubUses,
        publicHandle: function (h) { return { pub: h.pub }; },
        generate: function (a, ext, us) {
            checkUsages(us, all);
            var priUs = us.filter(function (u) { return privUses.indexOf(u) >= 0; }), pubUs = us.filter(function (u) { return pubUses.indexOf(u) >= 0; });
            if (!priUs.length) throw DE('SyntaxError', 'the private key needs a usage');
            var priv = new Uint8Array(N.random(n)), pub = pubOf(priv);
            return {
                publicKey: makeKey('public', true, { name: name }, pubUs, { pub: pub }),
                privateKey: makeKey('private', ext, { name: name }, priUs, { priv: priv, pub: pub })
            };
        },
        importKey: function (fmt, data, a, ext, us) {
            var h, priv = false;
            if (fmt === 'raw' || fmt === 'raw-public') {
                checkUsages(us, pubUses);
                if (data.length !== n) throw DE('DataError', 'bad key length');
                h = { pub: data };
            } else if (fmt === 'spki') {
                checkUsages(us, pubUses);
                var s = spkiRead(data);
                if (s.oid !== OID[name] || s.params) throw DE('DataError', 'not an ' + name + ' key');
                if (s.key.length !== n) throw DE('DataError', 'bad key length');
                h = { pub: s.key.slice() };
            } else if (fmt === 'pkcs8') {
                checkUsages(us, privUses);
                var p = pkcs8Read(data);
                if (p.oid !== OID[name] || p.params) throw DE('DataError', 'not an ' + name + ' key');
                var inner = derRead(p.key, 0);
                if (inner.tag !== 4 || inner.next !== p.key.length || inner.bytes.length !== n) throw DE('DataError', 'bad private key');
                var pk = inner.bytes.slice();
                h = { priv: pk, pub: pubOf(pk) };
                priv = true;
            } else if (fmt === 'jwk') {
                priv = data.d !== undefined;
                checkUsages(us, priv ? privUses : pubUses);
                jwkCommon(data, 'OKP', ext, us, ed ? 'sig' : 'enc');
                if (data.crv !== name) throw DE('DataError', "JWK 'crv' does not match");
                if (ed && data.alg !== undefined && data.alg !== name && data.alg !== 'EdDSA') throw DE('DataError', "JWK 'alg' does not match");
                if (data.x === undefined) throw DE('DataError', "JWK 'x' is missing");
                var x = unb64u(data.x);
                if (x.length !== n) throw DE('DataError', 'bad key length');
                if (priv) {
                    var d = unb64u(data.d);
                    if (d.length !== n) throw DE('DataError', 'bad key length');
                    if (!eq(pubOf(d), x)) throw DE('DataError', 'public key does not match');
                    h = { priv: d, pub: x };
                } else h = { pub: x };
            } else throw DE('NotSupportedError', 'format not supported');
            if (priv && !us.length) throw DE('SyntaxError', 'a private key needs a usage');
            /* (an X25519 / X448 public key: any 32 / 56 bytes, RFC 7748; one of small order fails at deriveBits, its secret all zero) */
            return makeKey(priv ? 'private' : 'public', ext, { name: name }, us, h);
        },
        exportKey: function (fmt, K) {
            var h = K.handle, algId = derSeq(derOid(OID[name]));
            if (fmt === 'raw' || fmt === 'raw-public') { if (K.type !== 'public') throw DE('InvalidAccessError', 'raw is for public keys'); return ab(h.pub); }
            if (fmt === 'spki') { if (K.type !== 'public') throw DE('InvalidAccessError', 'spki is for public keys'); return ab(spkiWrap(algId, h.pub)); }
            if (fmt === 'pkcs8') { if (K.type !== 'private') throw DE('InvalidAccessError', 'pkcs8 is for private keys'); return ab(pkcs8Wrap(algId, der(0x04, h.priv))); }
            if (fmt === 'jwk') {
                var j = { kty: 'OKP', crv: name, x: b64u(h.pub), key_ops: K.usages.slice(), ext: K.extractable };
                if (ed) j.alg = name;
                if (K.type === 'private') j.d = b64u(h.priv);
                return j;
            }
            throw DE('NotSupportedError', 'format not supported');
        }
    };
}
ALG.Ed25519 = okpAlg('Ed25519', ['verify'], ['sign']);
ALG.Ed448 = okpAlg('Ed448', ['verify'], ['sign']);
ALG.X25519 = okpAlg('X25519', [], ['deriveKey', 'deriveBits']);
ALG.X448 = okpAlg('X448', [], ['deriveKey', 'deriveBits']);
['Ed25519', 'Ed448'].forEach(function (nm) {
    var C = nm === 'Ed25519' ? ED25519 : ED448;
    ALG[nm].sign = function (a, K, d) {
        if (K.type !== 'private') throw DE('InvalidAccessError', 'not a private key');
        var ctx = a.context || new Uint8Array(0);
        if (ctx.length > 255) throw DE('OperationError', 'context too long');
        return edSign(C, K.handle.priv, d, ctx).buffer;
    };
    ALG[nm].verify = function (a, K, sig, d) {
        if (K.type !== 'public') throw DE('InvalidAccessError', 'not a public key');
        var ctx = a.context || new Uint8Array(0);
        if (ctx.length > 255) throw DE('OperationError', 'context too long');
        return edVerify(C, K.handle.pub, d, sig, ctx);
    };
});
ALG.X25519.deriveBits = ecdhBits(function () { return 'X25519'; }, true);
ALG.X448.deriveBits = ecdhBits(function () { return 'X448'; }, true);

/* HKDF, PBKDF2 */
function kdfAlg(name) {
    return {
        usages: ['deriveKey', 'deriveBits'],
        importKey: function (fmt, data, a, ext, us) {
            checkUsages(us, this.usages);
            if (fmt !== 'raw' && fmt !== 'raw-secret') throw DE('NotSupportedError', 'format not supported');
            if (ext) throw DE('SyntaxError', name + ' keys are not extractable');
            return makeKey('secret', false, { name: name }, us, data);
        },
        exportKey: function () { throw DE('NotSupportedError', name + ' keys cannot be exported'); },
        keyLength: function () { return null; }
    };
}
ALG.HKDF = kdfAlg('HKDF');
ALG.HKDF.deriveBits = function (a, K, length) {
    if (length === null || length === undefined) throw DE('OperationError', 'length is required');
    if (length % 8) throw DE('OperationError', 'length must be a multiple of 8');
    var r = N.hkdf(a.hash.name, ab(K.handle), ab(a.salt), ab(a.info), length / 8);
    if (!r) throw DE('OperationError', 'HKDF failed');
    return r;
};
ALG.PBKDF2 = kdfAlg('PBKDF2');
/* (Argon2's keys: a password as raw-secret, Modern Algorithms in the Web Cryptography API; derivation not done) */
['Argon2d', 'Argon2i', 'Argon2id'].forEach(function (n) {
    var A = kdfAlg(n), imp = A.importKey;
    A.importKey = function (fmt, data, a, ext, us) {
        if (fmt !== 'raw-secret') throw DE('NotSupportedError', 'format not supported');
        return imp.call(this, fmt, data, a, ext, us);
    };
    ALG[n] = A;
    REG.importKey[n] = 'Algorithm';
});
ALG.PBKDF2.deriveBits = function (a, K, length) {
    if (length === null || length === undefined) throw DE('OperationError', 'length is required');
    if (length % 8) throw DE('OperationError', 'length must be a multiple of 8');
    if (a.iterations === 0) throw DE('OperationError', 'iterations must not be 0');
    if (length === 0) return new ArrayBuffer(0);
    var r = N.pbkdf2(a.hash.name, ab(K.handle), ab(a.salt), a.iterations, length / 8);
    if (!r) throw DE('OperationError', 'PBKDF2 failed');
    return r;
};

var RAW_SECRET_ONLY = { 'ChaCha20-Poly1305': 1, 'AES-OCB': 1, KMAC128: 1, KMAC256: 1 };
/* ---- digests ---- */
function digestOf(a, d) {
    var L = a.outputLength;
    switch (a.name) {
    case 'cSHAKE128': case 'cSHAKE256':
        if (L % 8) throw DE('NotSupportedError', 'outputLength must be a multiple of 8');
        return cshake(a.name === 'cSHAKE128' ? 168 : 136, d, L / 8, a.functionName || new Uint8Array(0), a.customization || new Uint8Array(0)).buffer;
    case 'TurboSHAKE128': case 'TurboSHAKE256': {
        if (L === 0 || L % 8) throw DE('OperationError', 'outputLength must be a non-zero multiple of 8');
        var D = a.domainSeparation === undefined ? 0x1f : a.domainSeparation;
        if (D < 1 || D > 0x7f) throw DE('OperationError', 'domainSeparation must be 0x01 to 0x7F');
        return turboshake(a.name === 'TurboSHAKE128' ? 168 : 136, d, D, L / 8).buffer;
    }
    case 'KT128': case 'KT256':
        if (L === 0 || L % 8) throw DE('OperationError', 'outputLength must be a non-zero multiple of 8');
        return kt(a.name === 'KT128' ? 168 : 136, a.name === 'KT128' ? 32 : 64, d, a.customization || new Uint8Array(0), L / 8).buffer;
    }
    var r = N.digest(a.name, ab(d));
    if (!r) throw DE('OperationError', 'digest failed');
    return r;
}

/* ---- SubtleCrypto ---- */
function SubtleCrypto() { throw new TypeError('Illegal constructor'); }
var subtleObj = Object.create(SubtleCrypto.prototype);
function promised(f) {
    return new Promise(function (res, rej) {
        try { var v = f(); res(v); } catch (e) { rej(e); }
    });
}
/* (an op's steps: the arguments converted and normalized at once (TypeError / NotSupportedError reject), the work
 * itself after, in a task of its own) */
function later(f) {
    return new Promise(function (res, rej) {
        Promise.resolve().then(function () { try { res(f()); } catch (e) { rej(e); } });
    });
}
function checkThis(t) { if (!(t instanceof SubtleCrypto) && t !== subtleObj) throw new TypeError('Illegal invocation'); }
function argCount(n, need, name) { if (n < need) throw new TypeError("Failed to execute '" + name + "' on 'SubtleCrypto': " + need + ' arguments required, but only ' + n + ' present.'); }
function keyArg(k, what) { if (!isKey(k)) throw new TypeError(what + ' is not of type CryptoKey'); return k[KEY]; }
var FORMATS = ['raw', 'pkcs8', 'spki', 'jwk', 'raw-secret', 'raw-public', 'raw-private', 'raw-seed'];
function formatArg(f) { f = String(f); if (FORMATS.indexOf(f) < 0) throw new TypeError("'" + f + "' is not a valid KeyFormat"); return f; }
function doImport(fmt, data, alg, ext, us) {
    var impl = ALG[alg.name];
    if (!impl || !impl.importKey) throw DE('NotSupportedError', 'algorithm does not support importKey');
    var key = impl.importKey(fmt, data, alg, ext, us);
    var K = key[KEY];
    if ((K.type === 'secret' || K.type === 'private') && K.usages.length === 0) throw DE('SyntaxError', 'usages must not be empty');
    return key;
}
function doExport(fmt, K) {
    var impl = ALG[K.algorithm.name];
    if (K.algorithm.name === 'HKDF' || K.algorithm.name === 'PBKDF2' || /^Argon2/.test(K.algorithm.name)) throw DE('NotSupportedError', K.algorithm.name + ' keys cannot be exported');
    if (!K.extractable) throw DE('InvalidAccessError', 'key is not extractable');
    return impl.exportKey(fmt, K);
}
var methods = {
    digest: function digest(algorithm, data) {
        var self = this, args = arguments;
        return promised(function () {
            checkThis(self); argCount(args.length, 2, 'digest');
            var a = normalize(algorithm, 'digest'), d = bytesOf(data, 'data');
            return later(function () { return digestOf(a, d); });
        });
    },
    encrypt: function encrypt(algorithm, key, data) { return cipherOp(this, arguments, 'encrypt'); },
    decrypt: function decrypt(algorithm, key, data) { return cipherOp(this, arguments, 'decrypt'); },
    sign: function sign(algorithm, key, data) {
        var self = this, args = arguments;
        return promised(function () {
            checkThis(self); argCount(args.length, 3, 'sign');
            var a = normalize(algorithm, 'sign'), K = keyArg(key, 'key'), d = bytesOf(data, 'data');
            return later(function () {
                needAlg(K, a.name); needUsage(K, 'sign');
                return ALG[a.name].sign(a, K, d);
            });
        });
    },
    verify: function verify(algorithm, key, signature, data) {
        var self = this, args = arguments;
        return promised(function () {
            checkThis(self); argCount(args.length, 4, 'verify');
            var a = normalize(algorithm, 'verify'), K = keyArg(key, 'key'), s = bytesOf(signature, 'signature'), d = bytesOf(data, 'data');
            return later(function () {
                needAlg(K, a.name); needUsage(K, 'verify');
                return ALG[a.name].verify(a, K, s, d);
            });
        });
    },
    generateKey: function generateKey(algorithm, extractable, keyUsages) {
        var self = this, args = arguments;
        return promised(function () {
            checkThis(self); argCount(args.length, 3, 'generateKey');
            var a = normalize(algorithm, 'generateKey'), ext = !!extractable, us = usagesArg(keyUsages);
            return later(function () {
                var r = ALG[a.name].generate(a, ext, us);
                if (isKey(r)) {
                    var K = r[KEY];
                    if ((K.type === 'secret' || K.type === 'private') && K.usages.length === 0) throw DE('SyntaxError', 'usages must not be empty');
                } else if (r.privateKey[KEY].usages.length === 0) throw DE('SyntaxError', 'usages must not be empty');
                return r;
            });
        });
    },
    deriveKey: function deriveKey(algorithm, baseKey, derivedKeyType, extractable, keyUsages) {
        var self = this, args = arguments;
        return promised(function () {
            checkThis(self); argCount(args.length, 5, 'deriveKey');
            var a = normalize(algorithm, 'deriveBits'), K = keyArg(baseKey, 'baseKey');
            var imp = normalize(derivedKeyType, 'importKey'), len = normalize(derivedKeyType, 'keyLength');
            var ext = !!extractable, us = usagesArg(keyUsages);
            return later(function () {
                needAlg(K, a.name); needUsage(K, 'deriveKey');
                var length = ALG[len.name].keyLength(len);
                var bits = new Uint8Array(ALG[a.name].deriveBits(a, K, length));
                return doImport(RAW_SECRET_ONLY[imp.name] ? 'raw-secret' : 'raw', bits, imp, ext, us);
            });
        });
    },
    deriveBits: function deriveBits(algorithm, baseKey) {
        var length = arguments[2];
        var self = this, args = arguments;
        return promised(function () {
            checkThis(self); argCount(args.length, 2, 'deriveBits');
            var a = normalize(algorithm, 'deriveBits'), K = keyArg(baseKey, 'baseKey');
            var len = length === undefined || length === null ? null : enforceRange(length, 4294967295, 'length');
            return later(function () {
                needAlg(K, a.name); needUsage(K, 'deriveBits');
                return ALG[a.name].deriveBits(a, K, len);
            });
        });
    },
    importKey: function importKey(format, keyData, algorithm, extractable, keyUsages) {
        var self = this, args = arguments;
        return promised(function () {
            checkThis(self); argCount(args.length, 5, 'importKey');
            var fmt = formatArg(format), data;
            if (fmt === 'jwk' ? (keyData === null || typeof keyData !== 'object' || isBuffer(keyData)) : !isBuffer(keyData)) throw new TypeError('keyData does not match the format');
            var a = normalize(algorithm, 'importKey'), ext = !!extractable, us = usagesArg(keyUsages);
            /* (the key data as it is after the algorithm was normalized) */
            if (fmt === 'jwk') data = jwkDict(keyData);
            else data = bytesOf(keyData, 'keyData');
            return later(function () { return doImport(fmt, data, a, ext, us); });
        });
    },
    exportKey: function exportKey(format, key) {
        var self = this, args = arguments;
        return promised(function () {
            checkThis(self); argCount(args.length, 2, 'exportKey');
            var fmt = formatArg(format), K = keyArg(key, 'key');
            return later(function () {
                if (!ALG[K.algorithm.name] || !ALG[K.algorithm.name].exportKey) throw DE('NotSupportedError', 'cannot export');
                return doExport(fmt, K);
            });
        });
    },
    wrapKey: function wrapKey(format, key, wrappingKey, wrapAlgorithm) {
        var self = this, args = arguments;
        return promised(function () {
            checkThis(self); argCount(args.length, 4, 'wrapKey');
            var fmt = formatArg(format), K = keyArg(key, 'key'), W = keyArg(wrappingKey, 'wrappingKey'), a, wrap = true;
            try { a = normalize(wrapAlgorithm, 'wrapKey'); } catch (e) { if (e.name !== 'NotSupportedError') throw e; a = normalize(wrapAlgorithm, 'encrypt'); wrap = false; }
            return later(function () {
                needAlg(W, a.name); needUsage(W, 'wrapKey');
                if (!ALG[K.algorithm.name].exportKey) throw DE('NotSupportedError', 'cannot export');
                var e = doExport(fmt, K);
                var bytes = fmt === 'jwk' ? utf8(JSON.stringify(e)) : new Uint8Array(e);
                if (wrap && a.name === 'AES-KW' && fmt === 'jwk' && bytes.length % 8) bytes = concat(bytes, new Uint8Array(8 - bytes.length % 8).fill(0x20));
                return wrap ? ALG[a.name].wrap(a, W, bytes) : ALG[a.name].encrypt(a, W, bytes);
            });
        });
    },
    unwrapKey: function unwrapKey(format, wrappedKey, unwrappingKey, unwrapAlgorithm, unwrappedKeyAlgorithm, extractable, keyUsages) {
        var self = this, args = arguments;
        return promised(function () {
            checkThis(self); argCount(args.length, 7, 'unwrapKey');
            var fmt = formatArg(format), d = bytesOf(wrappedKey, 'wrappedKey'), W = keyArg(unwrappingKey, 'unwrappingKey'), a, wrap = true;
            try { a = normalize(unwrapAlgorithm, 'unwrapKey'); } catch (e) { if (e.name !== 'NotSupportedError') throw e; a = normalize(unwrapAlgorithm, 'decrypt'); wrap = false; }
            var imp = normalize(unwrappedKeyAlgorithm, 'importKey'), ext = !!extractable, us = usagesArg(keyUsages);
            return later(function () {
                needAlg(W, a.name); needUsage(W, 'unwrapKey');
                var bytes = new Uint8Array(wrap ? ALG[a.name].unwrap(a, W, d) : ALG[a.name].decrypt(a, W, d));
                var data;
                if (fmt === 'jwk') {
                    try { data = jwkDict(JSON.parse(new TextDecoder().decode(bytes))); } catch (e) { throw DE('DataError', 'wrapped JWK is not valid JSON'); }
                } else data = bytes;
                return doImport(fmt, data, imp, ext, us);
            });
        });
    }
};

/* ---- ML-KEM (FIPS 203) ---- */
function sha3_256(m) { return sponge(136, m, 0x06, 32, 24); }
function sha3_512(m) { return sponge(72, m, 0x06, 64, 24); }
function shake128(m, n) { return sponge(168, m, 0x1f, n, 24); }
function bitrev7(x) { var r = 0; for (var i = 0; i < 7; i++) { r = (r << 1) | (x & 1); x >>= 1; } return r; }
var KQ = 3329;
function kpow(b, e) { var r = 1; b %= KQ; while (e > 0) { if (e & 1) r = r * b % KQ; b = b * b % KQ; e >>= 1; } return r; }
var KZ = [], KG = [];
for (var zi = 0; zi < 128; zi++) { KZ.push(kpow(17, bitrev7(zi))); KG.push(kpow(17, 2 * bitrev7(zi) + 1)); }
function kmod(x) { x %= KQ; return x < 0 ? x + KQ : x; }
function kntt(f) {
    f = f.slice();
    var i = 1;
    for (var len = 128; len >= 2; len >>= 1)
        for (var st = 0; st < 256; st += 2 * len) {
            var z = KZ[i++];
            for (var j = st; j < st + len; j++) { var t = z * f[j + len] % KQ; f[j + len] = kmod(f[j] - t); f[j] = (f[j] + t) % KQ; }
        }
    return f;
}
function kintt(f) {
    f = f.slice();
    var i = 127;
    for (var len = 2; len <= 128; len <<= 1)
        for (var st = 0; st < 256; st += 2 * len) {
            var z = KZ[i--];
            for (var j = st; j < st + len; j++) { var t = f[j]; f[j] = (t + f[j + len]) % KQ; f[j + len] = z * kmod(f[j + len] - t) % KQ; }
        }
    for (var k = 0; k < 256; k++) f[k] = f[k] * 3303 % KQ;
    return f;
}
function kmul(f, g) {
    var h = new Array(256);
    for (var i = 0; i < 128; i++) {
        var a0 = f[2 * i], a1 = f[2 * i + 1], b0 = g[2 * i], b1 = g[2 * i + 1];
        h[2 * i] = (a0 * b0 + a1 * b1 % KQ * KG[i]) % KQ;
        h[2 * i + 1] = (a0 * b1 + a1 * b0) % KQ;
    }
    return h;
}
function kadd(a, b) { var r = new Array(256); for (var i = 0; i < 256; i++) r[i] = (a[i] + b[i]) % KQ; return r; }
function ksub(a, b) { var r = new Array(256); for (var i = 0; i < 256; i++) r[i] = kmod(a[i] - b[i]); return r; }
function byteEncode(F, d) {
    var out = new Uint8Array(32 * d), bit = 0;
    for (var i = 0; i < 256; i++) for (var b = 0; b < d; b++, bit++) if ((F[i] >> b) & 1) out[bit >> 3] |= 1 << (bit & 7);
    return out;
}
function byteDecode(B, d) {
    var F = new Array(256), bit = 0, m = d === 12 ? KQ : 1 << d;
    for (var i = 0; i < 256; i++) {
        var v = 0;
        for (var b = 0; b < d; b++, bit++) v |= ((B[bit >> 3] >> (bit & 7)) & 1) << b;
        F[i] = v % m;
    }
    return F;
}
function kcompress(x, d) { return Math.floor((x * (1 << (d + 1)) + KQ) / (2 * KQ)) & ((1 << d) - 1); }
function kdecompress(y, d) { return Math.floor((y * KQ * 2 + (1 << d)) / (1 << (d + 1))); }
function sampleNTT(rho, j, i) {
    var a = [], n = 840;
    while (true) {
        var B = shake128(concat(rho, new Uint8Array([j, i])), n), p = 0;
        a.length = 0;
        while (a.length < 256 && p + 3 <= B.length) {
            var d1 = B[p] | ((B[p + 1] & 15) << 8), d2 = (B[p + 1] >> 4) | (B[p + 2] << 4);
            if (d1 < KQ) a.push(d1);
            if (d2 < KQ && a.length < 256) a.push(d2);
            p += 3;
        }
        if (a.length === 256) return a;
        n *= 2;
    }
}
function cbd(B, eta) {
    var f = new Array(256), bit = function (k) { return (B[k >> 3] >> (k & 7)) & 1; };
    for (var i = 0; i < 256; i++) {
        var x = 0, y = 0;
        for (var j = 0; j < eta; j++) { x += bit(2 * i * eta + j); y += bit(2 * i * eta + eta + j); }
        f[i] = kmod(x - y);
    }
    return f;
}
function prf(eta, sd, n) { return shake256(concat(sd, new Uint8Array([n])), 64 * eta); }
var MLKEM = { 'ML-KEM-512': { k: 2, eta1: 3, du: 10, dv: 4, oid: '2.16.840.1.101.3.4.4.1' }, 'ML-KEM-768': { k: 3, eta1: 2, du: 10, dv: 4, oid: '2.16.840.1.101.3.4.4.2' },
              'ML-KEM-1024': { k: 4, eta1: 2, du: 11, dv: 5, oid: '2.16.840.1.101.3.4.4.3' } };
function kpkeKeyGen(P, d) {
    var g = sha3_512(concat(d, new Uint8Array([P.k]))), rho = g.subarray(0, 32), sigma = g.subarray(32), k = P.k, N0 = 0, i, j;
    var A = [];
    for (i = 0; i < k; i++) { A.push([]); for (j = 0; j < k; j++) A[i].push(sampleNTT(rho, j, i)); }
    var sv = [], ev = [];
    for (i = 0; i < k; i++) sv.push(kntt(cbd(prf(P.eta1, sigma, N0++), P.eta1)));
    for (i = 0; i < k; i++) ev.push(kntt(cbd(prf(P.eta1, sigma, N0++), P.eta1)));
    var parts = [], sparts = [];
    for (i = 0; i < k; i++) {
        var t = ev[i];
        for (j = 0; j < k; j++) t = kadd(t, kmul(A[i][j], sv[j]));
        parts.push(byteEncode(t, 12));
        sparts.push(byteEncode(sv[i], 12));
    }
    return { ek: concat.apply(null, parts.concat([rho])), dk: concat.apply(null, sparts) };
}
function kpkeEncrypt(P, ek, m, r) {
    var k = P.k, i, j, N0 = 0;
    var t = [];
    for (i = 0; i < k; i++) t.push(byteDecode(ek.subarray(384 * i, 384 * (i + 1)), 12));
    var rho = ek.subarray(384 * k);
    var A = [];
    for (i = 0; i < k; i++) { A.push([]); for (j = 0; j < k; j++) A[i].push(sampleNTT(rho, j, i)); }
    var y = [], e1 = [];
    for (i = 0; i < k; i++) y.push(kntt(cbd(prf(P.eta1, r, N0++), P.eta1)));
    for (i = 0; i < k; i++) e1.push(cbd(prf(2, r, N0++), 2));
    var e2 = cbd(prf(2, r, N0++), 2);
    var c1 = [];
    for (i = 0; i < k; i++) {
        var acc = new Array(256).fill(0);
        for (j = 0; j < k; j++) acc = kadd(acc, kmul(A[j][i], y[j]));
        var u = kadd(kintt(acc), e1[i]);
        c1.push(byteEncode(u.map(function (x) { return kcompress(x, P.du); }), P.du));
    }
    var accv = new Array(256).fill(0);
    for (i = 0; i < k; i++) accv = kadd(accv, kmul(t[i], y[i]));
    var mu = byteDecode(m, 1).map(function (x) { return kdecompress(x, 1); });
    var v = kadd(kadd(kintt(accv), e2), mu);
    return concat.apply(null, c1.concat([byteEncode(v.map(function (x) { return kcompress(x, P.dv); }), P.dv)]));
}
function kpkeDecrypt(P, dk, c) {
    var k = P.k, i, ul = 32 * P.du;
    var w = byteDecode(c.subarray(k * ul), P.dv).map(function (x) { return kdecompress(x, P.dv); });
    var acc = new Array(256).fill(0);
    for (i = 0; i < k; i++) {
        var u = byteDecode(c.subarray(i * ul, (i + 1) * ul), P.du).map(function (x) { return kdecompress(x, P.du); });
        acc = kadd(acc, kmul(byteDecode(dk.subarray(384 * i, 384 * (i + 1)), 12), kntt(u)));
    }
    w = ksub(w, kintt(acc));
    return byteEncode(w.map(function (x) { return kcompress(x, 1); }), 1);
}
function mlkemKeyGen(P, seed) {
    var d = seed.subarray(0, 32), z = seed.subarray(32, 64), kp = kpkeKeyGen(P, d);
    return { ek: kp.ek, dk: concat(kp.dk, kp.ek, sha3_256(kp.ek), z), seed: seed.slice() };
}
function mlkemEncaps(P, ek) {
    var k = P.k;
    if (ek.length !== 384 * k + 32) throw DE('OperationError', 'invalid encapsulation key');
    for (var i = 0; i < k; i++) {
        var part = ek.subarray(384 * i, 384 * (i + 1));
        if (!eq(byteEncode(byteDecode(part, 12), 12), part)) throw DE('OperationError', 'invalid encapsulation key');
    }
    var m = new Uint8Array(N.random(32));
    var g = sha3_512(concat(m, sha3_256(ek))), K = g.subarray(0, 32), r = g.subarray(32);
    return { sharedKey: K.slice(), ciphertext: kpkeEncrypt(P, ek, m, r) };
}
function mlkemDecaps(P, dk, c) {
    var k = P.k;
    if (c.length !== 32 * (P.du * k + P.dv)) throw DE('OperationError', 'invalid ciphertext');
    if (dk.length !== 768 * k + 96) throw DE('OperationError', 'invalid decapsulation key');
    var dkp = dk.subarray(0, 384 * k), ek = dk.subarray(384 * k, 768 * k + 32), h = dk.subarray(768 * k + 32, 768 * k + 64), z = dk.subarray(768 * k + 64);
    if (!eq(sha3_256(ek), h)) throw DE('OperationError', 'invalid decapsulation key');
    var m2 = kpkeDecrypt(P, dkp, c);
    var g = sha3_512(concat(m2, h)), K2 = g.subarray(0, 32), r2 = g.subarray(32);
    var Kbar = shake256(concat(z, c), 32);
    var c2 = kpkeEncrypt(P, ek, m2, r2);
    return eq(c, c2) ? K2.slice() : Kbar;
}

/* ---- ML-DSA (FIPS 204) ---- */
var DQ = 8380417;
function dmod(x) { x %= DQ; return x < 0 ? x + DQ : x; }
function dmul(a, b) {
    /* (products past 2^53: split) */
    var bh = Math.floor(b / 65536), bl = b % 65536;
    return dmod(dmod(a * bh) * 65536 + a * bl);
}
function dpow(b, e) { var r = 1; while (e > 0) { if (e & 1) r = dmul(r, b); b = dmul(b, b); e >>= 1; } return r; }
function bitrev8(x) { var r = 0; for (var i = 0; i < 8; i++) { r = (r << 1) | (x & 1); x >>= 1; } return r; }
var DZ = [];
for (var di = 0; di < 256; di++) DZ.push(dpow(1753, bitrev8(di)));
function dntt(w) {
    w = w.slice();
    var m = 0;
    for (var len = 128; len >= 1; len >>= 1)
        for (var st = 0; st < 256; st += 2 * len) {
            var z = DZ[++m];
            for (var j = st; j < st + len; j++) { var t = dmul(z, w[j + len]); w[j + len] = dmod(w[j] - t); w[j] = dmod(w[j] + t); }
        }
    return w;
}
function dintt(w) {
    w = w.slice();
    var m = 256;
    for (var len = 1; len < 256; len <<= 1)
        for (var st = 0; st < 256; st += 2 * len) {
            var z = DQ - DZ[--m];
            for (var j = st; j < st + len; j++) { var t = w[j]; w[j] = dmod(t + w[j + len]); w[j + len] = dmul(z, dmod(t - w[j + len])); }
        }
    for (var k = 0; k < 256; k++) w[k] = dmul(w[k], 8347681);
    return w;
}
function dpmul(a, b) { var r = new Array(256); for (var i = 0; i < 256; i++) r[i] = dmul(a[i], b[i]); return r; }
function dpadd(a, b) { var r = new Array(256); for (var i = 0; i < 256; i++) r[i] = dmod(a[i] + b[i]); return r; }
function dpsub(a, b) { var r = new Array(256); for (var i = 0; i < 256; i++) r[i] = dmod(a[i] - b[i]); return r; }
var MLDSA = {
    'ML-DSA-44': { k: 4, l: 4, eta: 2, tau: 39, beta: 78, g1: 1 << 17, g2: (DQ - 1) / 88, omega: 80, lam: 128, oid: '2.16.840.1.101.3.4.3.17' },
    'ML-DSA-65': { k: 6, l: 5, eta: 4, tau: 49, beta: 196, g1: 1 << 19, g2: (DQ - 1) / 32, omega: 55, lam: 192, oid: '2.16.840.1.101.3.4.3.18' },
    'ML-DSA-87': { k: 8, l: 7, eta: 2, tau: 60, beta: 120, g1: 1 << 19, g2: (DQ - 1) / 32, omega: 75, lam: 256, oid: '2.16.840.1.101.3.4.3.19' }
};
/* (bit packing: values in [0, 2^b)) */
function packBits(vals, b) {
    var out = new Uint8Array(Math.ceil(vals.length * b / 8)), bit = 0;
    for (var i = 0; i < vals.length; i++) { var v = vals[i]; for (var k = 0; k < b; k++, bit++) if (Math.floor(v / Math.pow(2, k)) & 1) out[bit >> 3] |= 1 << (bit & 7); }
    return out;
}
function unpackBits(B, b, n) {
    var out = new Array(n), bit = 0;
    for (var i = 0; i < n; i++) { var v = 0; for (var k = 0; k < b; k++, bit++) if ((B[bit >> 3] >> (bit & 7)) & 1) v += Math.pow(2, k); out[i] = v; }
    return out;
}
function bitlen(x) { var n = 0; while (x > 0) { n++; x = Math.floor(x / 2); } return n; }
/* (simple bit pack of coefficients in [-a, b]: b - w) */
function bitPack(w, a, b) { return packBits(w.map(function (x) { return b - (x > DQ / 2 ? x - DQ : x); }), bitlen(a + b)); }
function bitUnpack(B, a, b) { return unpackBits(B, bitlen(a + b), 256).map(function (v) { return dmod(b - v); }); }
function rejNTT(rho, s, r) {
    var a = [], n = 168 * 5;
    while (true) {
        var B = shake128(concat(rho, new Uint8Array([s, r])), n), p = 0;
        a.length = 0;
        while (a.length < 256 && p + 3 <= B.length) {
            var v = B[p] | (B[p + 1] << 8) | ((B[p + 2] & 0x7f) << 16);
            if (v < DQ) a.push(v);
            p += 3;
        }
        if (a.length === 256) return a;
        n *= 2;
    }
}
function rejBounded(rho, nonce, eta) {
    var a = [], n = 136 * 2;
    while (true) {
        var B = shake256(concat(rho, new Uint8Array([nonce & 255, nonce >> 8])), n);
        a.length = 0;
        for (var p = 0; p < B.length && a.length < 256; p++) {
            var z0 = B[p] & 15, z1 = B[p] >> 4;
            [z0, z1].forEach(function (z) {
                if (a.length >= 256) return;
                if (eta === 2 && z < 15) a.push(dmod(2 - (z % 5)));
                else if (eta === 4 && z < 9) a.push(dmod(4 - z));
            });
        }
        if (a.length === 256) return a;
        n *= 2;
    }
}
function expandA(P, rho) {
    var A = [];
    for (var r = 0; r < P.k; r++) { A.push([]); for (var s2 = 0; s2 < P.l; s2++) A[r].push(rejNTT(rho, s2, r)); }
    return A;
}
function expandS(P, rho) {
    var s1 = [], s2 = [];
    for (var r = 0; r < P.l; r++) s1.push(rejBounded(rho, r, P.eta));
    for (r = 0; r < P.k; r++) s2.push(rejBounded(rho, r + P.l, P.eta));
    return [s1, s2];
}
function power2round(r) { var rp = dmod(r), r0 = rp % 8192; if (r0 > 4096) r0 -= 8192; return [(rp - r0) / 8192, r0]; }
function decompose(P, r) {
    var rp = dmod(r), r0 = rp % (2 * P.g2);
    if (r0 > P.g2) r0 -= 2 * P.g2;
    var r1;
    if (rp - r0 === DQ - 1) { r1 = 0; r0 -= 1; }
    else r1 = (rp - r0) / (2 * P.g2);
    return [r1, r0];
}
function highBits(P, r) { return decompose(P, r)[0]; }
function lowBits(P, r) { return decompose(P, r)[1]; }
function makeHint(P, z, r) { return highBits(P, r) !== highBits(P, dmod(r + z)) ? 1 : 0; }
function useHint(P, h, r) {
    var m = (DQ - 1) / (2 * P.g2), d = decompose(P, r);
    if (h === 1 && d[1] > 0) return (d[0] + 1) % m;
    if (h === 1 && d[1] <= 0) return (d[0] - 1 + m) % m;
    return d[0];
}
function sampleInBall(P, rho) {
    var c = new Array(256).fill(0), B = shake256(rho, 8 + 256 * 4), signs = 0n;
    for (var i = 0; i < 8; i++) signs |= BigInt(B[i]) << BigInt(8 * i);
    var p = 8;
    for (var i2 = 256 - P.tau; i2 < 256; i2++) {
        var j;
        do { j = B[p++]; } while (j > i2);
        c[i2] = c[j];
        c[j] = (signs & 1n) ? DQ - 1 : 1;
        signs >>= 1n;
    }
    return c;
}
function centered(x) { return x > (DQ - 1) / 2 ? x - DQ : x; }
function infNorm(v) { var m = 0; for (var i = 0; i < v.length; i++) for (var j = 0; j < 256; j++) { var a = Math.abs(centered(v[i][j])); if (a > m) m = a; } return m; }
function mldsaKeyGen(P, xi) {
    var H = shake256(concat(xi, new Uint8Array([P.k, P.l])), 128);
    var rho = H.subarray(0, 32), rhop = H.subarray(32, 96), K = H.subarray(96, 128);
    var A = expandA(P, rho), S = expandS(P, rhop), s1 = S[0], s2 = S[1];
    var s1h = s1.map(dntt), t1 = [], t0 = [];
    for (var i = 0; i < P.k; i++) {
        var acc = new Array(256).fill(0);
        for (var j = 0; j < P.l; j++) acc = dpadd(acc, dpmul(A[i][j], s1h[j]));
        var t = dpadd(dintt(acc), s2[i]);
        t1.push(t.map(function (x) { return power2round(x)[0]; }));
        t0.push(t.map(function (x) { return power2round(x)[1]; }));
    }
    var pk = concat.apply(null, [rho].concat(t1.map(function (p) { return packBits(p, 10); })));
    var tr = shake256(pk, 64);
    var sk = concat.apply(null, [rho, K, tr].concat(s1.map(function (p) { return bitPack(p, P.eta, P.eta); }), s2.map(function (p) { return bitPack(p, P.eta, P.eta); }),
        t0.map(function (p) { return packBits(p.map(function (x) { return 4096 - x; }), 13); })));
    return { pk: pk, sk: sk, seed: xi.slice() };
}
function skDecode(P, sk) {
    var rho = sk.subarray(0, 32), K = sk.subarray(32, 64), tr = sk.subarray(64, 128), off = 128, eb = bitlen(2 * P.eta) * 32;
    var s1 = [], s2 = [], t0 = [];
    for (var i = 0; i < P.l; i++, off += eb) s1.push(bitUnpack(sk.subarray(off, off + eb), P.eta, P.eta));
    for (i = 0; i < P.k; i++, off += eb) s2.push(bitUnpack(sk.subarray(off, off + eb), P.eta, P.eta));
    for (i = 0; i < P.k; i++, off += 416) t0.push(unpackBits(sk.subarray(off, off + 416), 13, 256).map(function (v) { return dmod(4096 - v); }));
    return { rho: rho, K: K, tr: tr, s1: s1, s2: s2, t0: t0 };
}
function hintPack(P, h) {
    var y = new Uint8Array(P.omega + P.k), idx = 0;
    for (var i = 0; i < P.k; i++) { for (var j = 0; j < 256; j++) if (h[i][j]) y[idx++] = j; y[P.omega + i] = idx; }
    return y;
}
function hintUnpack(P, y) {
    var h = [], idx = 0;
    for (var i = 0; i < P.k; i++) {
        h.push(new Array(256).fill(0));
        var end = y[P.omega + i];
        if (end < idx || end > P.omega) return null;
        var first = idx;
        while (idx < end) {
            if (idx > first && y[idx - 1] >= y[idx]) return null;
            h[i][y[idx]] = 1;
            idx++;
        }
    }
    for (var k = idx; k < P.omega; k++) if (y[k] !== 0) return null;
    return h;
}
function mldsaSignInternal(P, sk, Mp, rnd) {
    var d = skDecode(P, sk), A = expandA(P, d.rho);
    var s1h = d.s1.map(dntt), s2h = d.s2.map(dntt), t0h = d.t0.map(dntt);
    var mu = shake256(concat(d.tr, Mp), 64), rhopp = shake256(concat(d.K, rnd, mu), 64);
    var gb = bitlen(P.g1 - 1) + 1, kappa = 0;
    for (var guard = 0; guard < 1000; guard++, kappa += P.l) {
        var y = [];
        for (var r = 0; r < P.l; r++) {
            var nn = kappa + r;
            var v = shake256(concat(rhopp, new Uint8Array([nn & 255, nn >> 8])), 32 * gb);
            y.push(unpackBits(v, gb, 256).map(function (x) { return dmod(P.g1 - x); }));
        }
        var yh = y.map(dntt), w = [];
        for (var i = 0; i < P.k; i++) {
            var acc = new Array(256).fill(0);
            for (var j = 0; j < P.l; j++) acc = dpadd(acc, dpmul(A[i][j], yh[j]));
            w.push(dintt(acc));
        }
        var w1 = w.map(function (p) { return p.map(function (x) { return highBits(P, x); }); });
        var w1b = (DQ - 1) / (2 * P.g2) - 1;
        var ct = shake256(concat.apply(null, [mu].concat(w1.map(function (p) { return packBits(p, bitlen(w1b)); }))), P.lam / 4);
        var c = sampleInBall(P, ct), ch = dntt(c);
        var cs1 = s1h.map(function (p) { return dintt(dpmul(ch, p)); }), cs2 = s2h.map(function (p) { return dintt(dpmul(ch, p)); });
        var z = y.map(function (p, k2) { return dpadd(p, cs1[k2]); });
        var r0 = w.map(function (p, k2) { return dpsub(p, cs2[k2]).map(function (x) { return lowBits(P, x); }); });
        if (infNorm(z) >= P.g1 - P.beta || infNorm(r0) >= P.g2 - P.beta) continue;
        var ct0 = t0h.map(function (p) { return dintt(dpmul(ch, p)); });
        var h = [], cnt = 0;
        for (i = 0; i < P.k; i++) {
            h.push(new Array(256));
            for (j = 0; j < 256; j++) {
                h[i][j] = makeHint(P, dmod(DQ - ct0[i][j]), dmod(w[i][j] - cs2[i][j] + ct0[i][j]));
                cnt += h[i][j];
            }
        }
        if (infNorm(ct0) >= P.g2 || cnt > P.omega) continue;
        return concat.apply(null, [ct].concat(z.map(function (p) { return bitPack(p, P.g1 - 1, P.g1); }), [hintPack(P, h)]));
    }
    throw DE('OperationError', 'signing failed');
}
function mldsaVerifyInternal(P, pk, Mp, sig) {
    var cl = P.lam / 4, gb = bitlen(P.g1 - 1) + 1, zb = 32 * gb;
    if (sig.length !== cl + P.l * zb + P.omega + P.k) return false;
    if (pk.length !== 32 + 320 * P.k) return false;
    var rho = pk.subarray(0, 32), t1 = [];
    for (var i = 0; i < P.k; i++) t1.push(unpackBits(pk.subarray(32 + 320 * i, 32 + 320 * (i + 1)), 10, 256));
    var ct = sig.subarray(0, cl), z = [];
    for (i = 0; i < P.l; i++) z.push(bitUnpack(sig.subarray(cl + i * zb, cl + (i + 1) * zb), P.g1 - 1, P.g1));
    var h = hintUnpack(P, sig.subarray(cl + P.l * zb));
    if (!h) return false;
    if (infNorm(z) >= P.g1 - P.beta) return false;
    var A = expandA(P, rho), tr = shake256(pk, 64), mu = shake256(concat(tr, Mp), 64);
    var c = sampleInBall(P, ct), ch = dntt(c), zh = z.map(dntt);
    var w1 = [];
    for (i = 0; i < P.k; i++) {
        var acc = new Array(256).fill(0);
        for (var j = 0; j < P.l; j++) acc = dpadd(acc, dpmul(A[i][j], zh[j]));
        var t1h = dntt(t1[i].map(function (x) { return dmod(x * 8192); }));
        var wa = dintt(dpsub(acc, dpmul(ch, t1h)));
        w1.push(wa.map(function (x, k2) { return useHint(P, h[i][k2], x); }));
    }
    var w1b = (DQ - 1) / (2 * P.g2) - 1;
    var ct2 = shake256(concat.apply(null, [mu].concat(w1.map(function (p) { return packBits(p, bitlen(w1b)); }))), cl);
    return eq(ct, ct2);
}
function mldsaMp(ctx, M) { return concat(new Uint8Array([0, ctx.length]), ctx, M); }

/* ---- hybrid KEMs (draft-irtf-cfrg-concrete-hybrid-kems, C2PRI combiner): ML-KEM with X25519 / P-256 / P-384 ---- */
var HYB = {
    'MLKEM768-X25519': { pq: 'ML-KEM-768', t: 'X25519', tseed: 32, nscalar: 32, nelem: 32, label: new Uint8Array([0x5c, 0x2e, 0x2f, 0x2f, 0x5e, 0x5c]) },
    'MLKEM768-P256': { pq: 'ML-KEM-768', t: 'P-256', tseed: 128, nscalar: 32, nelem: 65, label: utf8('MLKEM768-P256'),
                       n: 0xffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551n },
    'MLKEM1024-P384': { pq: 'ML-KEM-1024', t: 'P-384', tseed: 48, nscalar: 48, nelem: 97, label: utf8('MLKEM1024-P384'),
                        n: 0xffffffffffffffffffffffffffffffffffffffffffffffffc7634d81f4372ddf581a0db248b0a77aecec196accc52973n }
};
function hybScalar(H, seedT) {
    if (H.t === 'X25519') return seedT.slice(0, 32);
    for (var st = 0; st + H.nscalar <= seedT.length; st += H.nscalar) {
        var c = seedT.subarray(st, st + H.nscalar), v = bigOf(c);
        if (v !== 0n && v < H.n) return c.slice();
    }
    throw DE('OperationError', 'no valid scalar');
}
function hybPoint(H, sk) {
    var p = N.ecPublic(H.t, ab(sk));
    if (!p) throw DE('OperationError', 'invalid scalar');
    return new Uint8Array(p);
}
function hybDerive(H, seed) {
    var full = shake256(seed, 64 + H.tseed), P = MLKEM[H.pq];
    var kp = mlkemKeyGen(P, full.subarray(0, 64)), dkT = hybScalar(H, full.subarray(64)), ekT = hybPoint(H, dkT);
    return { seed: seed.slice(), pub: concat(kp.ek, ekT), dkPQ: kp.dk, dkT: dkT, ekT: ekT };
}
function hybEcdh(H, sk, pt) {
    var r = N.ecdh(H.t, ab(sk), ab(pt));
    if (!r) throw DE('OperationError', 'key agreement failed');
    return new Uint8Array(r);
}
function hybEncaps(H, ek) {
    var P = MLKEM[H.pq], npq = 384 * P.k + 32;
    if (ek.length !== npq + H.nelem) throw DE('OperationError', 'invalid encapsulation key');
    var ekT = ek.subarray(npq), r = mlkemEncaps(P, ek.subarray(0, npq));
    var skE = hybScalar(H, new Uint8Array(N.random(H.tseed))), ctT = hybPoint(H, skE), ssT = hybEcdh(H, skE, ekT);
    return { sharedKey: sha3_256(concat(r.sharedKey, ssT, ctT, ekT, H.label)), ciphertext: concat(r.ciphertext, ctT) };
}
function hybDecaps(H, seed, ct) {
    var P = MLKEM[H.pq], nct = 32 * (P.du * P.k + P.dv);
    if (ct.length !== nct + H.nelem) throw DE('OperationError', 'invalid ciphertext');
    var d = hybDerive(H, seed), ctT = ct.subarray(nct);
    var ssPQ = mlkemDecaps(P, d.dkPQ, ct.subarray(0, nct)), ssT = hybEcdh(H, d.dkT, ctT);
    return sha3_256(concat(ssPQ, ssT, ctT, d.ekT, H.label));
}

/* ML-KEM and ML-DSA as WebCrypto algorithms: handles {seed, pub, priv (expanded)} */
function pqAlg(name, P, kem, H) {
    var pubUses = kem ? ['encapsulateKey', 'encapsulateBits'] : ['verify'], privUses = kem ? ['decapsulateKey', 'decapsulateBits'] : ['sign'];
    var seedLen = H ? 32 : kem ? 64 : 32;
    function fromSeed(seed) {
        if (H) { var hd = hybDerive(H, seed); return { seed: hd.seed, pub: hd.pub, priv: hd.seed }; }
        if (kem) { var r = mlkemKeyGen(P, seed); return { seed: r.seed, pub: r.ek, priv: r.dk }; }
        var q = mldsaKeyGen(P, seed);
        return { seed: q.seed, pub: q.pk, priv: q.sk };
    }
    return {
        usages: pubUses.concat(privUses), pubUsages: pubUses, kem: kem, P: P,
        publicHandle: function (h) { return { pub: h.pub }; },
        generate: function (a, ext, us) {
            checkUsages(us, pubUses.concat(privUses));
            var h = fromSeed(new Uint8Array(N.random(seedLen)));
            var pubUs = us.filter(function (u) { return pubUses.indexOf(u) >= 0; }), priUs = us.filter(function (u) { return privUses.indexOf(u) >= 0; });
            if (!kem && !priUs.length) throw DE('SyntaxError', 'the private key needs a usage');
            return { publicKey: makeKey('public', true, { name: name }, pubUs, { pub: h.pub }), privateKey: makeKey('private', ext, { name: name }, priUs, h) };
        },
        importKey: function (fmt, data, a, ext, us) {
            var h, priv;
            if (fmt === 'raw-public') {
                checkUsages(us, pubUses);
                if (H && data.length !== 384 * MLKEM[H.pq].k + 32 + H.nelem) throw DE('DataError', 'bad public key length');
                h = { pub: data }; priv = false;
            }
            else if (H && (fmt === 'spki' || fmt === 'pkcs8')) throw DE('NotSupportedError', 'format not supported');
            else if (fmt === 'raw-seed') {
                checkUsages(us, privUses);
                if (data.length !== seedLen) throw DE('DataError', 'bad seed length');
                h = fromSeed(data); priv = true;
            } else if (fmt === 'spki') {
                checkUsages(us, pubUses);
                var sp = spkiRead(data);
                if (sp.oid !== P.oid) throw DE('DataError', 'algorithm does not match');
                if (sp.params) throw DE('DataError', 'unexpected parameters');
                h = { pub: sp.key.slice() }; priv = false;
            } else if (fmt === 'pkcs8') {
                checkUsages(us, privUses);
                var pk = pkcs8Read(data);
                if (pk.oid !== P.oid) throw DE('DataError', 'algorithm does not match');
                if (pk.params) throw DE('DataError', 'unexpected parameters');
                var el = derRead(pk.key, 0);
                if (el.next !== pk.key.length) throw DE('DataError', 'bad private key');
                if (el.tag === 0x80) {
                    if (el.bytes.length !== seedLen) throw DE('DataError', 'bad seed length');
                    h = fromSeed(el.bytes.slice());
                } else if (el.tag === 0x04 || el.tag === 0x30) throw DE('NotSupportedError', 'only the seed form is supported');
                else throw DE('DataError', 'bad private key');
                priv = true;
            } else if (fmt === 'jwk') {
                priv = data.priv !== undefined;
                checkUsages(us, priv ? privUses : pubUses);
                if (data.kty !== 'AKP') throw DE('DataError', "JWK 'kty' must be AKP");
                if (data.alg !== name) throw DE('DataError', "JWK 'alg' does not match");
                jwkCommon(data, 'AKP', ext, us, kem ? 'enc' : 'sig');
                if (data.pub === undefined && !priv) throw DE('DataError', "JWK 'pub' is missing");
                var pubb = data.pub === undefined ? null : unb64u(data.pub);
                if (priv) {
                    var sd = unb64u(data.priv);
                    if (sd.length !== seedLen) throw DE('DataError', 'bad seed length');
                    h = fromSeed(sd);
                    if (pubb && !eq(h.pub, pubb)) throw DE('DataError', 'public key does not match');
                } else {
                    if (H && pubb.length !== 384 * MLKEM[H.pq].k + 32 + H.nelem) throw DE('DataError', 'bad public key length');
                    h = { pub: pubb };
                }
            } else throw DE('NotSupportedError', 'format not supported');
            return makeKey(priv ? 'private' : 'public', ext, { name: name }, us, h);
        },
        exportKey: function (fmt, K) {
            var h = K.handle, algId = H ? null : derSeq(derOid(P.oid));
            if (H && (fmt === 'spki' || fmt === 'pkcs8')) throw DE('NotSupportedError', 'format not supported');
            if (fmt === 'raw-public') { if (K.type !== 'public') throw DE('InvalidAccessError', 'raw-public is for public keys'); return ab(h.pub); }
            if (fmt === 'raw-seed') { if (K.type !== 'private') throw DE('InvalidAccessError', 'raw-seed is for private keys'); return ab(h.seed); }
            if (fmt === 'spki') { if (K.type !== 'public') throw DE('InvalidAccessError', 'spki is for public keys'); return ab(spkiWrap(algId, h.pub)); }
            if (fmt === 'pkcs8') { if (K.type !== 'private') throw DE('InvalidAccessError', 'pkcs8 is for private keys'); return ab(pkcs8Wrap(algId, der(0x80, h.seed))); }
            if (fmt === 'jwk') {
                var j = { kty: 'AKP', alg: name, pub: b64u(h.pub), key_ops: K.usages.slice(), ext: K.extractable };
                if (K.type === 'private') j.priv = b64u(h.seed);
                return j;
            }
            throw DE('NotSupportedError', 'format not supported');
        },
        sign: function (a, K, d) {
            var ctx = a.context || new Uint8Array(0);
            if (ctx.length > 255) throw DE('OperationError', 'context too long');
            if (K.type !== 'private') throw DE('InvalidAccessError', 'not a private key');
            return mldsaSignInternal(P, K.handle.priv, mldsaMp(ctx, d), new Uint8Array(N.random(32))).buffer;
        },
        verify: function (a, K, sig, d) {
            var ctx = a.context || new Uint8Array(0);
            if (ctx.length > 255) throw DE('OperationError', 'context too long');
            if (K.type !== 'public') throw DE('InvalidAccessError', 'not a public key');
            return mldsaVerifyInternal(P, K.handle.pub, mldsaMp(ctx, d), sig);
        },
        encapsulate: function (a, K) {
            if (K.type !== 'public') throw DE('InvalidAccessError', 'not a public key');
            return H ? hybEncaps(H, K.handle.pub) : mlkemEncaps(P, K.handle.pub);
        },
        decapsulate: function (a, K, c) {
            if (K.type !== 'private') throw DE('InvalidAccessError', 'not a private key');
            return H ? hybDecaps(H, K.handle.seed, c) : mlkemDecaps(P, K.handle.priv, c);
        },
        sharedKeyLength: function () { return 256; }
    };
}
for (var kn_ in MLKEM) ALG[kn_] = pqAlg(kn_, MLKEM[kn_], true);
for (var dn_ in MLDSA) ALG[dn_] = pqAlg(dn_, MLDSA[dn_], false);
for (var hn_ in HYB) ALG[hn_] = pqAlg(hn_, MLKEM[HYB[hn_].pq], true, HYB[hn_]);

/* encapsulate / decapsulate */
function encapArgs(op, args, n) { argCount(args.length, n, op); }
methods.encapsulateBits = function encapsulateBits(algorithm, key) {
    var self = this, args = arguments;
    return promised(function () {
        checkThis(self); encapArgs('encapsulateBits', args, 2);
        var a = normalize(algorithm, 'encapsulate'), K = keyArg(key, 'encapsulationKey');
        return later(function () {
            needAlg(K, a.name); needUsage(K, 'encapsulateBits');
            var r = ALG[a.name].encapsulate(a, K);
            return { sharedKey: ab(r.sharedKey), ciphertext: ab(r.ciphertext) };
        });
    });
};
methods.encapsulateKey = function encapsulateKey(algorithm, key, sharedKeyAlgorithm, extractable, keyUsages) {
    var self = this, args = arguments;
    return promised(function () {
        checkThis(self); encapArgs('encapsulateKey', args, 5);
        var a = normalize(algorithm, 'encapsulate'), K = keyArg(key, 'encapsulationKey'), imp = normalize(sharedKeyAlgorithm, 'importKey');
        var ext = !!extractable, us = usagesArg(keyUsages);
        return later(function () {
            needAlg(K, a.name); needUsage(K, 'encapsulateKey');
            var r = ALG[a.name].encapsulate(a, K);
            var sk = doImport(RAW_SECRET_ONLY[imp.name] ? 'raw-secret' : 'raw', r.sharedKey, imp, ext, us);
            return { sharedKey: sk, ciphertext: ab(r.ciphertext) };
        });
    });
};
methods.decapsulateBits = function decapsulateBits(algorithm, key, ciphertext) {
    var self = this, args = arguments;
    return promised(function () {
        checkThis(self); encapArgs('decapsulateBits', args, 3);
        var a = normalize(algorithm, 'decapsulate'), K = keyArg(key, 'decapsulationKey'), c = bytesOf(ciphertext, 'ciphertext');
        return later(function () {
            needAlg(K, a.name); needUsage(K, 'decapsulateBits');
            return ab(ALG[a.name].decapsulate(a, K, c));
        });
    });
};
methods.decapsulateKey = function decapsulateKey(algorithm, key, ciphertext, sharedKeyAlgorithm, extractable, keyUsages) {
    var self = this, args = arguments;
    return promised(function () {
        checkThis(self); encapArgs('decapsulateKey', args, 6);
        var a = normalize(algorithm, 'decapsulate'), K = keyArg(key, 'decapsulationKey'), c = bytesOf(ciphertext, 'ciphertext');
        var imp = normalize(sharedKeyAlgorithm, 'importKey'), ext = !!extractable, us = usagesArg(keyUsages);
        return later(function () {
            needAlg(K, a.name); needUsage(K, 'decapsulateKey');
            var bits = ALG[a.name].decapsulate(a, K, c);
            return doImport(RAW_SECRET_ONLY[imp.name] ? 'raw-secret' : 'raw', bits, imp, ext, us);
        });
    });
};

/* getPublicKey(key, usages) */
methods.getPublicKey = function getPublicKey(key, keyUsages) {
    var self = this, args = arguments;
    return promised(function () {
        checkThis(self); argCount(args.length, 2, 'getPublicKey');
        var K = keyArg(key, 'key'), us = usagesArg(keyUsages), impl = ALG[K.algorithm.name];
        if (!impl || !impl.publicHandle) throw DE('NotSupportedError', 'the algorithm has no public keys');
        return later(function () {
            if (K.type !== 'private') throw DE('InvalidAccessError', 'not a private key');
            checkUsages(us, impl.pubUsages);
            return makeKey('public', true, cloneAlg(K.algorithm), us, impl.publicHandle(K.handle));
        });
    });
};

/* ---- SubtleCrypto.supports(operation, algorithm, lengthOrAdditionalAlgorithm) ---- */
var SUPPORT_OPS = ['encrypt', 'decrypt', 'sign', 'verify', 'digest', 'generateKey', 'deriveKey', 'deriveBits', 'importKey', 'exportKey', 'wrapKey', 'unwrapKey',
    'encapsulateKey', 'encapsulateBits', 'decapsulateKey', 'decapsulateBits', 'getPublicKey'];
function determineSupport(op, a, length) {
    try {
        switch (op) {
        case 'generateKey':
            if (AES[a.name] || a.name === 'AES-OCB') return [128, 192, 256].indexOf(a.length) >= 0;
            if (a.name === 'HMAC') return a.length !== 0;
            if (/^KMAC/.test(a.name)) return a.length === undefined || (a.length > 0 && a.length % 8 === 0);
            if (RSA[a.name]) { var ev = bigOf(a.publicExponent); return (ev === 3n || ev === 65537n) && a.modulusLength >= 256 && a.modulusLength % 8 === 0 && a.modulusLength <= 16384; }
            if (a.name === 'ECDSA' || a.name === 'ECDH') return !!CURVES[a.namedCurve];
            return !!(ALG[a.name] && ALG[a.name].generate);
        case 'importKey': case 'exportKey':
            if ((a.name === 'ECDSA' || a.name === 'ECDH') && op === 'importKey') return !!CURVES[a.namedCurve];
            return !!ALG[a.name];
        case 'encrypt': case 'decrypt':
            switch (a.name) {
            case 'AES-CBC': return a.iv.length === 16;
            case 'AES-CTR': return a.counter.length === 16 && a.length > 0 && a.length <= 128;
            case 'AES-GCM': return a.iv.length > 0 && (a.tagLength === undefined || [32, 64, 96, 104, 112, 120, 128].indexOf(a.tagLength) >= 0);
            case 'AES-OCB': return a.iv.length >= 1 && a.iv.length <= 15 && (a.tagLength === undefined || [64, 96, 128].indexOf(a.tagLength) >= 0);
            case 'ChaCha20-Poly1305': return a.iv.length === 12 && (a.tagLength === undefined || a.tagLength === 128);
            }
            return true;
        case 'sign': case 'verify':
            if (a.name === 'Ed448' && a.context && a.context.length > 255) return false;
            if (/^ML-DSA/.test(a.name) && a.context && a.context.length > 255) return false;
            if (/^KMAC/.test(a.name)) return a.outputLength % 8 === 0;
            return true;
        case 'digest':
            if (/^cSHAKE/.test(a.name)) return a.outputLength % 8 === 0;
            if (/^TurboSHAKE/.test(a.name)) return a.outputLength > 0 && a.outputLength % 8 === 0 && (a.domainSeparation === undefined || (a.domainSeparation >= 1 && a.domainSeparation <= 0x7f));
            if (/^KT/.test(a.name)) return a.outputLength > 0 && a.outputLength % 8 === 0;
            return true;
        case 'deriveBits':
            if (a.name === 'HKDF') return length !== null && length % 8 === 0 && length <= 255 * { 'SHA-1': 160, 'SHA-256': 256, 'SHA-384': 384, 'SHA-512': 512 }[a.hash.name];
            if (a.name === 'PBKDF2') return length !== null && length % 8 === 0 && a.iterations > 0;
            if (a.name === 'ECDH' && length !== null) { var P_ = keyOf(a.public); return length <= 8 * CURVES[P_.algorithm.namedCurve] - (P_.algorithm.namedCurve === 'P-521' ? 7 : 0); }
            if ((a.name === 'X25519' || a.name === 'X448') && length !== null) return length <= 8 * OKPLEN[a.name];
            if (/^Argon2/.test(a.name)) return length !== null && length >= 32 && length % 8 === 0;
            return true;
        case 'keyLength':
            ALG[a.name].keyLength(a);
            return true;
        case 'wrapKey': case 'unwrapKey': return true;
        case 'encapsulate': case 'decapsulate': return true;
        }
    } catch (e) { return false; }
    return false;
}
function checkSupport(op, alg, length) {
    if (op === 'encapsulateKey' || op === 'encapsulateBits') op = 'encapsulate';
    if (op === 'decapsulateKey' || op === 'decapsulateBits') op = 'decapsulate';
    var a;
    if (op === 'getPublicKey') {
        try { a = normalize(alg, 'exportKey'); } catch (e) { return false; }
        return !!(ALG[a.name] && ALG[a.name].publicHandle);
    }
    if (!REG[op]) return false;
    try { a = normalize(alg, op); } catch (e) {
        if (op === 'wrapKey') return checkSupport('encrypt', alg, length);
        if (op === 'unwrapKey') return checkSupport('decrypt', alg, length);
        return false;
    }
    return determineSupport(op, a, length);
}
function supports(operation, algorithm, lengthOrAdditionalAlgorithm) {
    if (arguments.length < 2) throw new TypeError("Failed to execute 'supports' on 'SubtleCrypto': 2 arguments required, but only " + arguments.length + ' present.');
    var op = String(operation), third = lengthOrAdditionalAlgorithm;
    if (SUPPORT_OPS.indexOf(op) < 0) return false;
    var additional = third !== undefined && third !== null && (typeof third === 'object' || typeof third === 'string') ? third : undefined;
    var length = null;
    if (additional === undefined && third !== undefined && third !== null) length = enforceRange(third, 4294967295, 'length');
    if (additional !== undefined) {
        if ((op === 'deriveKey' || op === 'unwrapKey') && !checkSupport('importKey', additional, null)) return false;
        if (op === 'wrapKey' && !checkSupport('exportKey', additional, null)) return false;
        if (op === 'encapsulateKey' || op === 'decapsulateKey') {
            var imp;
            try { imp = normalize(additional, 'importKey'); } catch (e) { return false; }
            if (!determineSupport('importKey', imp, null)) return false;
            try { doImport(RAW_SECRET_ONLY[imp.name] ? 'raw-secret' : 'raw', new Uint8Array(32), imp, false, (ALG[imp.name].usages || []).slice(0, 1)); } catch (e) { return false; }
        }
        if (op === 'deriveKey') {
            if (!checkSupport('keyLength', additional, null)) return false;
            var la = normalize(additional, 'keyLength');
            length = ALG[la.name].keyLength(la);
            op = 'deriveBits';
        }
    }
    if (op === 'deriveKey') op = 'deriveBits';
    return checkSupport(op, algorithm, length);
}
Object.defineProperty(SubtleCrypto, 'supports', { value: supports, writable: true, enumerable: true, configurable: true });

function cipherOp(self, args, op) {
    return promised(function () {
        checkThis(self); argCount(args.length, 3, op);
        var a = normalize(args[0], op), K = keyArg(args[1], 'key'), d = bytesOf(args[2], 'data');
        return later(function () {
            needAlg(K, a.name); needUsage(K, op);
            return ALG[a.name][op](a, K, d);
        });
    });
}
/* (defined below, after the later methods) */
for (var m in methods) Object.defineProperty(SubtleCrypto.prototype, m, { value: methods[m], writable: true, enumerable: true, configurable: true });
Object.defineProperty(SubtleCrypto.prototype, Symbol.toStringTag, { value: 'SubtleCrypto', configurable: true });

/* ---- Crypto ---- */
function Crypto() { throw new TypeError('Illegal constructor'); }
var cryptoObj = Object.create(Crypto.prototype);
Object.defineProperty(Crypto.prototype, 'subtle', { get: function () {
    if (this !== cryptoObj && !(this instanceof Crypto)) throw new TypeError('Illegal invocation');
    return subtleObj;
}, enumerable: true, configurable: true });
Object.defineProperty(Crypto.prototype, 'getRandomValues', { value: function getRandomValues(array) {
    if (this !== cryptoObj && !(this instanceof Crypto)) throw new TypeError('Illegal invocation');
    if (arguments.length < 1) throw new TypeError("Failed to execute 'getRandomValues' on 'Crypto': 1 argument required, but only 0 present.");
    if (!ArrayBuffer.isView(array) || array instanceof DataView) throw new TypeError("Failed to execute 'getRandomValues' on 'Crypto': parameter 1 is not of type 'ArrayBufferView'.");
    if (array instanceof Float32Array || array instanceof Float64Array || (typeof Float16Array === 'function' && array instanceof Float16Array))
        throw DE('TypeMismatchError', 'The provided ArrayBufferView is of type float.');
    if (array.byteLength > 65536) {
        var QE = global.QuotaExceededError;
        if (typeof QE === 'function') { try { throw new QE("The ArrayBufferView's byte length (" + array.byteLength + ') exceeds the number of bytes of entropy available via this API (65536).'); } catch (e) { if (e instanceof QE) throw e; } }
        throw DE('QuotaExceededError', "The ArrayBufferView's byte length (" + array.byteLength + ') exceeds the number of bytes of entropy available via this API (65536).');
    }
    var r = new Uint8Array(N.random(array.byteLength));
    new Uint8Array(array.buffer, array.byteOffset, array.byteLength).set(r);
    return array;
}, writable: true, enumerable: true, configurable: true });
Object.defineProperty(Crypto.prototype, 'randomUUID', { value: function randomUUID() {
    if (this !== cryptoObj && !(this instanceof Crypto)) throw new TypeError('Illegal invocation');
    var b = new Uint8Array(N.random(16));
    b[6] = (b[6] & 0x0f) | 0x40; b[8] = (b[8] & 0x3f) | 0x80;
    var h = Array.prototype.map.call(b, function (x) { return (x < 16 ? '0' : '') + x.toString(16); }).join('');
    return h.slice(0, 8) + '-' + h.slice(8, 12) + '-' + h.slice(12, 16) + '-' + h.slice(16, 20) + '-' + h.slice(20);
}, writable: true, enumerable: true, configurable: true });
Object.defineProperty(Crypto.prototype, Symbol.toStringTag, { value: 'Crypto', configurable: true });

function iface(name, C) {
    Object.defineProperty(C, 'name', { value: name, configurable: true });
    Object.defineProperty(C, 'length', { value: 0, configurable: true });
    Object.defineProperty(C, 'prototype', { writable: false, enumerable: false, configurable: false });
    Object.defineProperty(C.prototype, 'constructor', { value: C, writable: true, enumerable: false, configurable: true });
    Object.defineProperty(global, name, { value: C, writable: true, enumerable: false, configurable: true });
}
iface('Crypto', Crypto);
iface('SubtleCrypto', SubtleCrypto);
iface('CryptoKey', CryptoKey);
/* ([SameObject] readonly attribute Crypto crypto; subtle only in a secure context) */
var secure = global.isSecureContext !== false;
if (!secure) { delete Crypto.prototype.subtle; delete global.SubtleCrypto; }
var desc = Object.getOwnPropertyDescriptor(global, 'crypto');
try {
    Object.defineProperty(global, 'crypto', { get: function () { return cryptoObj; }, set: function () { }, enumerable: true, configurable: true });
} catch (e) { void desc; }
})
