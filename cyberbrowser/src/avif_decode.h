/*
 * AVIF still images (AV1 Image File Format): the HEIF container read here, its AV1 pictures decoded by the
 * AV1 decoder the media code already links (ffmpeg's libdav1d).
 */
#ifndef AVIF_DECODE_H
#define AVIF_DECODE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* (an AVIF file, by its ftyp brands; with *w, *h its displayed size, rotation applied: 0 not known) */
bool avif_probe(const uint8_t *d, size_t n, int *w, int *h);
/* (its primary image as RGBA, w * h * 4 bytes, malloc'ed; NULL: not decodable) */
uint8_t *avif_decode_rgba(const uint8_t *d, size_t n, int *w, int *h);
/* (an AV1 decoder there is to decode one with) */
bool avif_decoder_available(void);

#endif
