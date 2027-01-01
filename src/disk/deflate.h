/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * deflate.h - a small DEFLATE compressor (RFC 1951) in the zlib wrapper
 * (RFC 1950), for `vslop export` (disk/ova_export.h): each grain of a
 * streamOptimized VMDK (disk/vmdk_write.h) is one zlib stream.
 *
 * What it does: greedy LZ77 over a 32 KB window (3-byte hash, chains cut
 * at DEFL_CHAIN), coded with the fixed Huffman codes (one block); when that
 * would not be smaller than the input, stored blocks instead. No dynamic
 * Huffman tables, no lazy matching: a grain compresses worse than with
 * zlib's default level, never larger than defl_bound().
 *
 * Input is the VM's own disk (the owner's data, not an attacker's choice
 * of format), but nothing here trusts it: every write is bounded by the
 * caller's out size, and the output is checked by disk/inflate.h in the
 * tests and the fuzz target (tests/fuzz/fuzz_deflate.c).
 */
#ifndef VSLOP_DISK_DEFLATE_H
#define VSLOP_DISK_DEFLATE_H
#include <stddef.h>
#include <stdint.h>

#define DEFL_MAX_IN  (1u << 20)   /* bytes of input per call */
#define DEFL_CHAIN   48           /* matches tried per position */

/* the most bytes defl_zlib() writes for n bytes of input */
#define defl_bound(n) ((size_t)(n) + 5 * ((size_t)(n) / 65535 + 1) + 6)

typedef struct DeflWork DeflWork;
/* the compressor's tables (256 KB); NULL = out of memory */
DeflWork *defl_new(void);
void defl_free(DeflWork *w);
/* in[0..n) (n <= DEFL_MAX_IN) as one zlib stream into out (at least
 * defl_bound(n) bytes); returns its length, 0 when n or outmax is too
 * large or too small */
size_t defl_zlib(DeflWork *w, const uint8_t *in, size_t n, uint8_t *out, size_t outmax);
/* Adler-32 (zlib's), continued from a (1 to start) */
uint32_t defl_adler32(uint32_t a, const uint8_t *p, size_t n);

#endif /* VSLOP_DISK_DEFLATE_H */
