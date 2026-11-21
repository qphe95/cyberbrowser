/* webcrypto.c - the primitives under the Web Cryptography API (browser/webcrypto.js does the API itself: algorithm
 * normalization, CryptoKey, key formats, errors).  Each native takes and returns ArrayBuffers; a failure of the
 * operation returns null (the JS side makes it an OperationError), a bad argument throws.  Installed as
 * globalThis.__cyberWC, which webcrypto.js takes and removes.
 *
 *   digest(name, data)                         SHA-1/256/384/512, SHA3-256/384/512
 *   hmac(hash, key, data)
 *   aes(mode, encrypt, key, iv, data, aad, tagBits)   mode: "ecb" (no padding), "cbc" (PKCS#7), "gcm", "chacha"
 *   rsaGen(bits, exponent)                     -> PKCS#1 RSAPrivateKey DER
 *   rsaPublic(der)                             -> PKCS#1 RSAPublicKey DER of a private key, or null
 *   rsaCheck(der, isPrivate)                   -> true if the key parses and is consistent
 *   rsa(op, der, hash, data, extra, param)     op: sign15 verify15 signPss verifyPss encOaep decOaep
 *   ecGen(curve)                               -> [private scalar, public point]; curve: P-256 P-384 P-521 X25519 X448
 *   ecPublic(curve, priv)                      -> public point (uncompressed / raw u)
 *   ecCheck(curve, pub)                        -> true if the point is on the curve
 *   ecdsa(sign, curve, hash, key, data, sig)   raw r||s signatures
 *   ecdh(curve, priv, pub)                     -> shared secret
 *   hkdf(hash, ikm, salt, info, len) / pbkdf2(hash, password, salt, iterations, len)
 *   random(n)
 */
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <quickjs.h>
#include <quickjs_gc_unified.h>
#include "browser_api_impl.h"
#include "browser_api_impl_internal.h"
#include "psa/crypto.h"
#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS 1
#include "mbedtls/private/rsa.h"
#include "rsa_internal.h"

static int g_psa_ready;
static void wc_init(void)
{
    if (!g_psa_ready) g_psa_ready = psa_crypto_init() == PSA_SUCCESS;
}
static int wc_rng(void *p, unsigned char *out, size_t n)
{
    (void)p;
    wc_init();
    return psa_generate_random(out, n) == PSA_SUCCESS ? 0 : -1;
}

/* (the bytes of an ArrayBuffer or a view argument) */
static const uint8_t *wc_bytes(JSContextHandle ctx, GCValue v, size_t *len)
{
    *len = 0;
    if (JS_IsUndefined(v) || JS_IsNull(v)) { static const uint8_t z = 0; return &z; }
    size_t n = 0;
    uint8_t *p = JS_GetArrayBuffer(ctx, &n, v);
    if (p) { *len = n; return p; }
    if (JS_HasException(ctx)) JS_GetException(ctx);
    size_t off = 0, blen = 0, bpe = 0;
    GCValue buf = JS_GetTypedArrayBuffer(ctx, v, &off, &blen, &bpe);
    if (JS_IsException(buf)) { JS_GetException(ctx); return NULL; }
    p = JS_GetArrayBuffer(ctx, &n, buf);
    if (!p) return NULL;
    *len = blen;
    return p + off;
}
static GCValue wc_buf(JSContextHandle ctx, const uint8_t *p, size_t n) { return JS_NewArrayBufferCopy(ctx, p, n); }
static char *wc_str(JSContextHandle ctx, GCValue v, char *out, size_t cap)
{
    const char *s = JS_ToCString(ctx, v);
    if (!s) { out[0] = 0; return out; }
    snprintf(out, cap, "%s", s);
    JS_FreeCString(ctx, s);
    return out;
}
static psa_algorithm_t wc_hash_alg(const char *h)
{
    if (!strcmp(h, "SHA-1")) return PSA_ALG_SHA_1;
    if (!strcmp(h, "SHA-256")) return PSA_ALG_SHA_256;
    if (!strcmp(h, "SHA-384")) return PSA_ALG_SHA_384;
    if (!strcmp(h, "SHA-512")) return PSA_ALG_SHA_512;
    if (!strcmp(h, "SHA3-256")) return PSA_ALG_SHA3_256;
    if (!strcmp(h, "SHA3-384")) return PSA_ALG_SHA3_384;
    if (!strcmp(h, "SHA3-512")) return PSA_ALG_SHA3_512;
    return 0;
}
static mbedtls_md_type_t wc_md(const char *h)
{
    if (!strcmp(h, "SHA-1")) return MBEDTLS_MD_SHA1;
    if (!strcmp(h, "SHA-256")) return MBEDTLS_MD_SHA256;
    if (!strcmp(h, "SHA-384")) return MBEDTLS_MD_SHA384;
    if (!strcmp(h, "SHA-512")) return MBEDTLS_MD_SHA512;
    return MBEDTLS_MD_NONE;
}
#define ARGB(i, name, lenv) size_t lenv; const uint8_t *name = wc_bytes(ctx, argc > (i) ? argv[i] : JS_UNDEFINED, &lenv); \
    if (!name) return JS_ThrowTypeError(ctx, "WebCrypto: a BufferSource was expected")

static GCValue wc_digest(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    char h[32];
    wc_str(ctx, argv[0], h, sizeof h);
    ARGB(1, d, dn);
    psa_algorithm_t a = wc_hash_alg(h);
    if (!a) return JS_NULL;
    wc_init();
    uint8_t out[64];
    size_t ol = 0;
    if (psa_hash_compute(a, d, dn, out, sizeof out, &ol) != PSA_SUCCESS) return JS_NULL;
    return wc_buf(ctx, out, ol);
}

/* (a volatile key of type t, bits, usage and algorithm) */
static int wc_import(psa_key_type_t t, psa_algorithm_t alg, psa_key_usage_t use, const uint8_t *k, size_t kn, psa_key_id_t *id)
{
    psa_key_attributes_t at = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&at, t);
    psa_set_key_algorithm(&at, alg);
    psa_set_key_usage_flags(&at, use | PSA_KEY_USAGE_EXPORT);
    wc_init();
    int ok = psa_import_key(&at, k, kn, id) == PSA_SUCCESS;
    psa_reset_key_attributes(&at);
    return ok;
}

static GCValue wc_hmac(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    char h[32];
    wc_str(ctx, argv[0], h, sizeof h);
    ARGB(1, k, kn);
    ARGB(2, d, dn);
    psa_algorithm_t ha = wc_hash_alg(h);
    if (!ha) return JS_NULL;
    uint8_t out[64];
    size_t ol = 0;
    /* (an empty key: HMAC of a zero-length key, which PSA won't import; the block of zeros is the same key) */
    uint8_t zero[128];
    if (kn == 0) { memset(zero, 0, sizeof zero); k = zero; kn = 1; }
    psa_key_id_t id = 0;
    if (!wc_import(PSA_KEY_TYPE_HMAC, PSA_ALG_HMAC(ha), PSA_KEY_USAGE_SIGN_MESSAGE, k, kn, &id)) return JS_NULL;
    psa_status_t st = psa_mac_compute(id, PSA_ALG_HMAC(ha), d, dn, out, sizeof out, &ol);
    psa_destroy_key(id);
    if (st != PSA_SUCCESS) return JS_NULL;
    return wc_buf(ctx, out, ol);
}

static GCValue wc_aes(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    char mode[16];
    wc_str(ctx, argv[0], mode, sizeof mode);
    int enc = JS_ToBool(ctx, argv[1]);
    ARGB(2, k, kn);
    ARGB(3, iv, ivn);
    ARGB(4, d, dn);
    ARGB(5, aad, aadn);
    int32_t tagbits = 128;
    if (argc > 6) JS_ToInt32(ctx, &tagbits, argv[6]);
    psa_key_id_t id = 0;
    GCValue ret = JS_NULL;
    if (!strcmp(mode, "gcm") || !strcmp(mode, "chacha")) {
        int cha = mode[0] == 'c';
        psa_algorithm_t a = cha ? PSA_ALG_CHACHA20_POLY1305 : PSA_ALG_AEAD_WITH_SHORTENED_TAG(PSA_ALG_GCM, tagbits / 8);
        if (!wc_import(cha ? PSA_KEY_TYPE_CHACHA20 : PSA_KEY_TYPE_AES, a, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT, k, kn, &id)) return JS_NULL;
        size_t cap = dn + 16, ol = 0;
        uint8_t *out = malloc(cap ? cap : 1);
        psa_status_t st = enc ? psa_aead_encrypt(id, a, iv, ivn, aad, aadn, d, dn, out, cap, &ol)
                              : psa_aead_decrypt(id, a, iv, ivn, aad, aadn, d, dn, out, cap, &ol);
        if (st == PSA_SUCCESS) ret = wc_buf(ctx, out, ol);
        free(out);
        psa_destroy_key(id);
        return ret;
    }
    psa_algorithm_t a = !strcmp(mode, "cbc") ? PSA_ALG_CBC_PKCS7 : PSA_ALG_ECB_NO_PADDING;
    if (!wc_import(PSA_KEY_TYPE_AES, a, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT, k, kn, &id)) return JS_NULL;
    psa_cipher_operation_t op = PSA_CIPHER_OPERATION_INIT;
    psa_status_t st = enc ? psa_cipher_encrypt_setup(&op, id, a) : psa_cipher_decrypt_setup(&op, id, a);
    size_t cap = dn + 32, ol = 0, fl = 0;
    uint8_t *out = malloc(cap);
    if (st == PSA_SUCCESS && a != PSA_ALG_ECB_NO_PADDING) st = psa_cipher_set_iv(&op, iv, ivn);
    if (st == PSA_SUCCESS) st = psa_cipher_update(&op, d, dn, out, cap, &ol);
    if (st == PSA_SUCCESS) st = psa_cipher_finish(&op, out + ol, cap - ol, &fl);
    if (st == PSA_SUCCESS) ret = wc_buf(ctx, out, ol + fl);
    else psa_cipher_abort(&op);
    free(out);
    psa_destroy_key(id);
    return ret;
}

/* ---- RSA (the mbedtls RSA module: any PSS salt length, OAEP labels) ---- */
static GCValue wc_rsa_gen(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val; (void)argc;
    int32_t bits = 0;
    JS_ToInt32(ctx, &bits, argv[0]);
    ARGB(1, e, en);
    if (bits < 256 || bits > 16384 || en == 0 || en > 8) return JS_NULL;
    int64_t ev = 0;
    for (size_t i = 0; i < en; i++) ev = (ev << 8) | e[i];
    if (ev < 3 || !(ev & 1)) return JS_NULL;
    mbedtls_rsa_context r;
    mbedtls_rsa_init(&r);
    GCValue ret = JS_NULL;
    if (mbedtls_rsa_gen_key(&r, wc_rng, NULL, (unsigned)bits, (int)ev) == 0) {
        size_t cap = (size_t)bits + 2048;
        uint8_t *buf = malloc(cap);
        unsigned char *p = buf + cap;
        int n = mbedtls_rsa_write_key(&r, buf, &p);
        if (n > 0) ret = wc_buf(ctx, buf + cap - n, (size_t)n);
        free(buf);
    }
    mbedtls_rsa_free(&r);
    return ret;
}
static int wc_rsa_load(mbedtls_rsa_context *r, const uint8_t *der, size_t n, int priv)
{
    mbedtls_rsa_init(r);
    int rc = priv ? mbedtls_rsa_parse_key(r, der, n) : mbedtls_rsa_parse_pubkey(r, der, n);
    if (rc != 0) return 0;
    if (priv ? mbedtls_rsa_check_privkey(r) != 0 : mbedtls_rsa_check_pubkey(r) != 0) return 0;
    return 1;
}
static GCValue wc_rsa_public(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    ARGB(0, der, dn);
    mbedtls_rsa_context r;
    if (!wc_rsa_load(&r, der, dn, 1)) { mbedtls_rsa_free(&r); return JS_NULL; }
    size_t cap = mbedtls_rsa_get_len(&r) + 64;
    uint8_t *buf = malloc(cap);
    unsigned char *p = buf + cap;
    int n = mbedtls_rsa_write_pubkey(&r, buf, &p);
    GCValue ret = n > 0 ? wc_buf(ctx, buf + cap - n, (size_t)n) : JS_NULL;
    free(buf);
    mbedtls_rsa_free(&r);
    return ret;
}
static GCValue wc_rsa_check(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    ARGB(0, der, dn);
    int priv = argc > 1 && JS_ToBool(ctx, argv[1]);
    mbedtls_rsa_context r;
    int ok = wc_rsa_load(&r, der, dn, priv);
    mbedtls_rsa_free(&r);
    return JS_NewBool(ctx, ok);
}
static GCValue wc_rsa(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    char op[16], h[16];
    wc_str(ctx, argv[0], op, sizeof op);
    ARGB(1, der, dn);
    wc_str(ctx, argv[2], h, sizeof h);
    ARGB(3, d, datn);
    ARGB(4, extra, xn);     /* (the signature to verify, or the OAEP label) */
    int32_t param = 0;
    if (argc > 5) JS_ToInt32(ctx, &param, argv[5]);
    int priv = !strcmp(op, "sign15") || !strcmp(op, "signPss") || !strcmp(op, "decOaep");
    mbedtls_md_type_t md = wc_md(h);
    if (md == MBEDTLS_MD_NONE) return JS_NULL;
    mbedtls_rsa_context r;
    if (!wc_rsa_load(&r, der, dn, priv)) { mbedtls_rsa_free(&r); return JS_NULL; }
    size_t klen = mbedtls_rsa_get_len(&r);
    uint8_t hash[64];
    size_t hl = 0;
    psa_algorithm_t ha = wc_hash_alg(h);
    wc_init();
    GCValue ret = JS_NULL;
    uint8_t *out = malloc(klen + 16);
    if (!strcmp(op, "encOaep") || !strcmp(op, "decOaep")) {
        mbedtls_rsa_set_padding(&r, MBEDTLS_RSA_PKCS_V21, md);
        if (op[0] == 'e') {
            if (mbedtls_rsa_rsaes_oaep_encrypt(&r, wc_rng, NULL, xn ? extra : NULL, xn, datn, d, out) == 0) ret = wc_buf(ctx, out, klen);
        } else {
            size_t ol = 0;
            if (datn == klen && mbedtls_rsa_rsaes_oaep_decrypt(&r, wc_rng, NULL, xn ? extra : NULL, xn, &ol, d, out, klen) == 0) ret = wc_buf(ctx, out, ol);
        }
        free(out);
        mbedtls_rsa_free(&r);
        return ret;
    }
    if (psa_hash_compute(ha, d, datn, hash, sizeof hash, &hl) != PSA_SUCCESS) { free(out); mbedtls_rsa_free(&r); return JS_NULL; }
    if (!strcmp(op, "sign15")) {
        mbedtls_rsa_set_padding(&r, MBEDTLS_RSA_PKCS_V15, md);
        if (mbedtls_rsa_pkcs1_sign(&r, wc_rng, NULL, md, (unsigned)hl, hash, out) == 0) ret = wc_buf(ctx, out, klen);
    } else if (!strcmp(op, "verify15")) {
        mbedtls_rsa_set_padding(&r, MBEDTLS_RSA_PKCS_V15, md);
        ret = JS_NewBool(ctx, xn == klen && mbedtls_rsa_pkcs1_verify(&r, md, (unsigned)hl, hash, extra) == 0);
    } else if (!strcmp(op, "signPss")) {
        mbedtls_rsa_set_padding(&r, MBEDTLS_RSA_PKCS_V21, md);
        if (mbedtls_rsa_rsassa_pss_sign_ext(&r, wc_rng, NULL, md, (unsigned)hl, hash, param, out) == 0) ret = wc_buf(ctx, out, klen);
    } else if (!strcmp(op, "verifyPss")) {
        mbedtls_rsa_set_padding(&r, MBEDTLS_RSA_PKCS_V21, md);
        ret = JS_NewBool(ctx, xn == klen && mbedtls_rsa_rsassa_pss_verify_ext(&r, md, (unsigned)hl, hash, md, param, extra) == 0);
    }
    free(out);
    mbedtls_rsa_free(&r);
    return ret;
}

/* ---- EC and Montgomery curves (PSA) ---- */
static int wc_curve(const char *c, psa_ecc_family_t *fam, size_t *bits)
{
    if (!strcmp(c, "P-256")) { *fam = PSA_ECC_FAMILY_SECP_R1; *bits = 256; return 1; }
    if (!strcmp(c, "P-384")) { *fam = PSA_ECC_FAMILY_SECP_R1; *bits = 384; return 1; }
    if (!strcmp(c, "P-521")) { *fam = PSA_ECC_FAMILY_SECP_R1; *bits = 521; return 1; }
    if (!strcmp(c, "X25519")) { *fam = PSA_ECC_FAMILY_MONTGOMERY; *bits = 255; return 1; }
    if (!strcmp(c, "X448")) { *fam = PSA_ECC_FAMILY_MONTGOMERY; *bits = 448; return 1; }
    return 0;
}
static GCValue wc_ec_gen(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val; (void)argc;
    char c[16];
    wc_str(ctx, argv[0], c, sizeof c);
    psa_ecc_family_t fam;
    size_t bits;
    if (!wc_curve(c, &fam, &bits)) return JS_NULL;
    wc_init();
    psa_key_attributes_t at = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&at, PSA_KEY_TYPE_ECC_KEY_PAIR(fam));
    psa_set_key_bits(&at, bits);
    psa_set_key_usage_flags(&at, PSA_KEY_USAGE_EXPORT);
    psa_key_id_t id = 0;
    GCValue ret = JS_NULL;
    if (psa_generate_key(&at, &id) == PSA_SUCCESS) {
        uint8_t pr[80], pu[160];
        size_t pl = 0, ul = 0;
        if (psa_export_key(id, pr, sizeof pr, &pl) == PSA_SUCCESS && psa_export_public_key(id, pu, sizeof pu, &ul) == PSA_SUCCESS) {
            ret = JS_NewArray(ctx);
            JS_SetPropertyUint32(ctx, ret, 0, wc_buf(ctx, pr, pl));
            JS_SetPropertyUint32(ctx, ret, 1, wc_buf(ctx, pu, ul));
        }
        psa_destroy_key(id);
    }
    psa_reset_key_attributes(&at);
    return ret;
}
static GCValue wc_ec_public(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    char c[16];
    wc_str(ctx, argv[0], c, sizeof c);
    ARGB(1, k, kn);
    psa_ecc_family_t fam;
    size_t bits;
    if (!wc_curve(c, &fam, &bits)) return JS_NULL;
    psa_key_id_t id = 0;
    if (!wc_import(PSA_KEY_TYPE_ECC_KEY_PAIR(fam), 0, 0, k, kn, &id)) return JS_NULL;
    uint8_t pu[160];
    size_t ul = 0;
    GCValue ret = psa_export_public_key(id, pu, sizeof pu, &ul) == PSA_SUCCESS ? wc_buf(ctx, pu, ul) : JS_NULL;
    psa_destroy_key(id);
    return ret;
}
static GCValue wc_ec_check(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    char c[16];
    wc_str(ctx, argv[0], c, sizeof c);
    ARGB(1, k, kn);
    psa_ecc_family_t fam;
    size_t bits;
    if (!wc_curve(c, &fam, &bits)) return JS_FALSE;
    psa_key_id_t id = 0;
    if (!wc_import(PSA_KEY_TYPE_ECC_PUBLIC_KEY(fam), 0, 0, k, kn, &id)) return JS_FALSE;
    psa_destroy_key(id);
    return JS_TRUE;
}
static GCValue wc_ecdsa(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    int sign = JS_ToBool(ctx, argv[0]);
    char c[16], h[16];
    wc_str(ctx, argv[1], c, sizeof c);
    wc_str(ctx, argv[2], h, sizeof h);
    ARGB(3, k, kn);
    ARGB(4, d, dn);
    ARGB(5, sig, sn);
    psa_ecc_family_t fam;
    size_t bits;
    psa_algorithm_t ha = wc_hash_alg(h);
    if (!wc_curve(c, &fam, &bits) || !ha) return JS_NULL;
    psa_algorithm_t a = PSA_ALG_ECDSA(ha);
    psa_key_id_t id = 0;
    if (!wc_import(sign ? PSA_KEY_TYPE_ECC_KEY_PAIR(fam) : PSA_KEY_TYPE_ECC_PUBLIC_KEY(fam), a,
                   sign ? PSA_KEY_USAGE_SIGN_MESSAGE : PSA_KEY_USAGE_VERIFY_MESSAGE, k, kn, &id)) return sign ? JS_NULL : JS_FALSE;
    GCValue ret;
    if (sign) {
        uint8_t out[160];
        size_t ol = 0;
        ret = psa_sign_message(id, a, d, dn, out, sizeof out, &ol) == PSA_SUCCESS ? wc_buf(ctx, out, ol) : JS_NULL;
    } else ret = JS_NewBool(ctx, psa_verify_message(id, a, d, dn, sig, sn) == PSA_SUCCESS);
    psa_destroy_key(id);
    return ret;
}
static GCValue wc_ecdh(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    char c[16];
    wc_str(ctx, argv[0], c, sizeof c);
    ARGB(1, k, kn);
    ARGB(2, pub, pn);
    psa_ecc_family_t fam;
    size_t bits;
    if (!wc_curve(c, &fam, &bits)) return JS_NULL;
    psa_key_id_t id = 0;
    if (!wc_import(PSA_KEY_TYPE_ECC_KEY_PAIR(fam), PSA_ALG_ECDH, PSA_KEY_USAGE_DERIVE, k, kn, &id)) return JS_NULL;
    uint8_t out[80];
    size_t ol = 0;
    GCValue ret = psa_raw_key_agreement(PSA_ALG_ECDH, id, pub, pn, out, sizeof out, &ol) == PSA_SUCCESS ? wc_buf(ctx, out, ol) : JS_NULL;
    psa_destroy_key(id);
    return ret;
}

/* ---- key derivation ---- */
static GCValue wc_hkdf(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    char h[16];
    wc_str(ctx, argv[0], h, sizeof h);
    ARGB(1, ikm, ikn);
    ARGB(2, salt, sn);
    ARGB(3, info, in);
    int32_t len = 0;
    JS_ToInt32(ctx, &len, argv[4]);
    psa_algorithm_t ha = wc_hash_alg(h);
    if (!ha || len < 0) return JS_NULL;
    wc_init();
    psa_key_derivation_operation_t op = PSA_KEY_DERIVATION_OPERATION_INIT;
    uint8_t *out = malloc((size_t)len + 1);
    GCValue ret = JS_NULL;
    if (psa_key_derivation_setup(&op, PSA_ALG_HKDF(ha)) == PSA_SUCCESS &&
        psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_SALT, salt, sn) == PSA_SUCCESS &&
        psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_SECRET, ikm, ikn) == PSA_SUCCESS &&
        psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_INFO, info, in) == PSA_SUCCESS &&
        psa_key_derivation_output_bytes(&op, out, (size_t)len) == PSA_SUCCESS)
        ret = wc_buf(ctx, out, (size_t)len);
    psa_key_derivation_abort(&op);
    free(out);
    return ret;
}
static GCValue wc_pbkdf2(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val;
    char h[16];
    wc_str(ctx, argv[0], h, sizeof h);
    ARGB(1, pw, pwn);
    ARGB(2, salt, sn);
    int32_t iters = 0, len = 0;
    JS_ToInt32(ctx, &iters, argv[3]);
    JS_ToInt32(ctx, &len, argv[4]);
    psa_algorithm_t ha = wc_hash_alg(h);
    if (!ha || iters <= 0 || len < 0) return JS_NULL;
    wc_init();
    psa_key_derivation_operation_t op = PSA_KEY_DERIVATION_OPERATION_INIT;
    uint8_t *out = malloc((size_t)len + 1);
    GCValue ret = JS_NULL;
    if (psa_key_derivation_setup(&op, PSA_ALG_PBKDF2_HMAC(ha)) == PSA_SUCCESS &&
        psa_key_derivation_input_integer(&op, PSA_KEY_DERIVATION_INPUT_COST, (uint64_t)iters) == PSA_SUCCESS &&
        psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_SALT, salt, sn) == PSA_SUCCESS &&
        psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_PASSWORD, pw, pwn) == PSA_SUCCESS &&
        psa_key_derivation_output_bytes(&op, out, (size_t)len) == PSA_SUCCESS)
        ret = wc_buf(ctx, out, (size_t)len);
    psa_key_derivation_abort(&op);
    free(out);
    return ret;
}
static GCValue wc_random(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv)
{
    (void)this_val; (void)argc;
    int32_t n = 0;
    JS_ToInt32(ctx, &n, argv[0]);
    if (n < 0 || n > (1 << 24)) return JS_NULL;
    uint8_t *b = malloc((size_t)n + 1);
    wc_rng(NULL, b, (size_t)n);
    GCValue r = wc_buf(ctx, b, (size_t)n);
    free(b);
    return r;
}

/* (fill a buffer with random bytes: getRandomValues) */
void webcrypto_random_fill(uint8_t *p, size_t n) { wc_rng(NULL, p, n); }

void webcrypto_install(JSContextHandle ctx, GCValue global)
{
    GCValue o = JS_NewObject(ctx);
    static const struct { const char *name; JSCFunction *fn; int n; } fns[] = {
        { "digest", wc_digest, 2 }, { "hmac", wc_hmac, 3 }, { "aes", wc_aes, 7 },
        { "rsaGen", wc_rsa_gen, 2 }, { "rsaPublic", wc_rsa_public, 1 }, { "rsaCheck", wc_rsa_check, 2 }, { "rsa", wc_rsa, 6 },
        { "ecGen", wc_ec_gen, 1 }, { "ecPublic", wc_ec_public, 2 }, { "ecCheck", wc_ec_check, 2 }, { "ecdsa", wc_ecdsa, 6 },
        { "ecdh", wc_ecdh, 3 }, { "hkdf", wc_hkdf, 5 }, { "pbkdf2", wc_pbkdf2, 5 }, { "random", wc_random, 1 },
    };
    for (size_t i = 0; i < sizeof fns / sizeof fns[0]; i++)
        JS_SetPropertyStr(ctx, o, fns[i].name, JS_NewCFunction(ctx, fns[i].fn, fns[i].name, fns[i].n));
    JS_SetPropertyStr(ctx, global, "__cyberWC", o);
}
