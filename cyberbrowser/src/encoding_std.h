/* encoding_std.h - the WHATWG Encoding Standard's decoders and encoders, every encoding (encoding_std.c) */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The encoding a label names (ASCII whitespace and case aside), its canonical name ("UTF-8", "EUC-KR", ...), or NULL
 * (browser/encoding.c). */
const char *encoding_name_for_label(const char *s, size_t n);

typedef struct EncDecoder EncDecoder;
/* A decoder for an encoding's canonical name; NULL for none.  fatal: an error stops decoding (enc_decode false) instead
 * of a U+FFFD. */
EncDecoder *enc_decoder_new(const char *name, bool fatal);
void enc_decoder_free(EncDecoder *d);
/* (back to its initial state) */
void enc_decoder_reset(EncDecoder *d);
/* n bytes more, each code point out through emit; flush: the end of the stream (what is pending an error).  false:
 * a fatal error (the decoder reset). */
bool enc_decode(EncDecoder *d, const uint8_t *s, size_t n, bool flush, void (*emit)(void *ud, uint32_t cp), void *ud);
/* bytes as UTF-8 (malloc'd, NUL-terminated, *out_n long); keep_nul: U+0000 as it is (an HTML document's), else U+FFFD */
char *enc_decode_utf8(EncDecoder *d, const uint8_t *s, size_t n, bool flush, bool keep_nul, size_t *out_n);

typedef struct EncEncoder EncEncoder;
/* An encoder for an encoding's canonical name (not UTF-8, UTF-16 or replacement: their output encoding is UTF-8); NULL
 * for none. */
EncEncoder *enc_encoder_new(const char *name);
void enc_encoder_free(EncEncoder *e);
/* One code point's bytes into out (room for 16): how many; -1: the encoding has none for it (an error with the code
 * point: the caller writes its replacement, through enc_encode_cp again, ISO-2022-JP's state switching as needed);
 * -2: an error with U+FFFD; -103: three bytes written (ISO-2022-JP's ESC ( B), then an error with the code point. */
int enc_encode_cp(EncEncoder *e, uint32_t cp, uint8_t *out);
/* The end of the input: ISO-2022-JP's escape back to ASCII. */
int enc_encode_end(EncEncoder *e, uint8_t *out);
