/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * inflate.h - a DEFLATE decoder (RFC 1951) with the zlib (RFC 1950) and
 * gzip (RFC 1952) wrappers, for OVA appliances (disk/ova.h): the grains of
 * a streamOptimized VMDK are zlib streams, and an OVF may name a file
 * compressed with gzip.
 *
 * Untrusted input: every code table is checked as it is built (an
 * over-subscribed or incomplete code is refused, as zlib does), every
 * distance against what was written, and the output is bounded by out_max
 * (the caller's limit from a declared size: a decompression bomb ends with
 * an error, not a full drive). Checksums are verified (Adler-32, CRC-32
 * and the gzip length). Pull model: the decoder asks io->read for more
 * input and hands io->write the output in pieces of at most INFL_WIN.
 *
 * Not implemented: preset dictionaries (zlib FDICT; refused), and writing
 * (vslop never compresses).
 */
#ifndef VSLOP_DISK_INFLATE_H
#define VSLOP_DISK_INFLATE_H
#include <stddef.h>
#include <stdint.h>

enum { INFL_RAW, INFL_ZLIB, INFL_GZIP };
#define INFL_WIN 32768u   /* the deflate window */

typedef struct {
    /* up to max bytes of input into buf (*got 0: the input has ended);
     * 0 = a read error */
    int (*read)(void *ctx, uint8_t *buf, size_t max, size_t *got);
    void *rctx;
    /* n bytes of output; 0 = stop (the caller's error) */
    int (*write)(void *ctx, const uint8_t *p, size_t n);
    void *wctx;
    uint64_t out_max;   /* more output than this is an error */
    uint64_t out_n;     /* set: the bytes written */
} InflIo;

/* Decode one stream (gzip: every member, until the input ends) of kind
 * wrap. 1 = ok; 0 = err says why. Allocates about 100 KB while it runs. */
int infl_run(InflIo *io, int wrap, char *err, size_t errn);
/* in[0..n) decoded into out (at most outmax bytes); 1 = ok, *outn set */
int infl_mem(const uint8_t *in, size_t n, int wrap, uint8_t *out, size_t outmax, size_t *outn, char *err, size_t errn);
/* CRC-32 (gzip's), continued from crc (0 to start) */
uint32_t infl_crc32(uint32_t crc, const uint8_t *p, size_t n);

#endif /* VSLOP_DISK_INFLATE_H */
